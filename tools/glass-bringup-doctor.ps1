# SPDX-License-Identifier: MIT
<#
.SYNOPSIS
    Unified multi-Mac (M1-M6) Windows-on-Apple-Silicon bring-up diagnostic tool.

.DESCRIPTION
    Dynamically inspects live SMBIOS, ACPI, PnP, driver, service, memory,
    display/GPU, NVMe storage, wireless/networking, audio/SpeakerGuard,
    platform subsystem, event-log stability, and power-state health on any
    Apple Silicon Mac running Windows 11 ARM64.

    Zero hardcoded Mac models or SoC IDs. Redacted by default: serial numbers,
    hostnames, usernames, MAC addresses, BSSIDs, SSIDs, and raw IP addresses
    are omitted or scrubbed unless explicitly opted in.

    Compatible with Windows PowerShell 5.1+ and PowerShell 7+. Pure ASCII
    console output and UTF-8 (no BOM) schema-v1 JSON reports for glass-hw-row.py.

.PARAMETER OutJson
    Write machine-readable schema-v1 JSON diagnostic report to this path
    (UTF-8 without BOM).

.PARAMETER Strict
    Exit with non-zero code (1) on critical failures: unwaived PnP Problem != 0,
    dirty system volume, Critical/BugCheck/WHEA/TDR events, missing/stopped
    AuroraSpeakerGuard on a speaker-equipped Mac, or failed core subsystems.

.PARAMETER AllowProblemIds
    Optional list of PnP InstanceId wildcard patterns whose Problem != 0 codes
    are waived (still recorded in JSON with allowed_problem=true).

.PARAMETER SummaryOnly
    Print a compact single-screen ASCII summary to stdout.

.PARAMETER EventWindowHours
    Lookback window in hours for stability events (default: 24). Ignored when
    -SinceBoot is specified.

.PARAMETER SinceBoot
    Measure stability events since LastBootUpTime instead of -EventWindowHours.

.PARAMETER SystemDrive
    System volume drive letter to query with fsutil dirty query (default: C:).

.PARAMETER IncludeSerial
    Opt-in switch to include raw SMBIOS serial number in output (default: off).
    Never enabled in redacted mode.

.PARAMETER GlassCommit
    Optional Glass repository commit SHA to embed in report metadata.

.PARAMETER AuraCommit
    Optional Aura repository commit SHA to embed in report metadata.

.PARAMETER MuCommit
    Optional Project Mu repository commit SHA to embed in report metadata.

.PARAMETER MesaCommit
    Optional Mesa repository commit SHA to embed in report metadata.

.PARAMETER Notes
    Optional short operator note to embed in report metadata.
#>
[CmdletBinding()]
param(
    [Parameter(Mandatory = $false)]
    [string]$OutJson,

    [switch]$Strict,

    [Parameter(Mandatory = $false)]
    [string[]]$AllowProblemIds = @(),

    [switch]$SummaryOnly,

    [Parameter(Mandatory = $false)]
    [ValidateRange(1, 720)]
    [int]$EventWindowHours = 24,

    [switch]$SinceBoot,

    [Parameter(Mandatory = $false)]
    [string]$SystemDrive = '',

    [switch]$IncludeSerial,

    [Parameter(Mandatory = $false)]
    [string]$GlassCommit = '',

    [Parameter(Mandatory = $false)]
    [string]$AuraCommit = '',

    [Parameter(Mandatory = $false)]
    [string]$MuCommit = '',

    [Parameter(Mandatory = $false)]
    [string]$MesaCommit = '',

    [Parameter(Mandatory = $false)]
    [string]$Notes = ''
)

Set-StrictMode -Version Latest
$ErrorActionPreference = 'Stop'

$script:SchemaVersion = 1
$script:ToolName = 'glass-bringup-doctor'
$script:Redacted = (-not [bool]$IncludeSerial)

$script:ProblemCodeNames = @{
    0  = 'OK'
    1  = 'not_configured'
    3  = 'corrupt_or_low_memory'
    10 = 'cannot_start'
    12 = 'resource_conflict'
    14 = 'restart_required'
    18 = 'reinstall_required'
    19 = 'registry_problem'
    21 = 'removing'
    22 = 'disabled'
    24 = 'not_present'
    28 = 'missing_driver'
    29 = 'firmware_disabled'
    31 = 'driver_load_failed'
    32 = 'service_disabled'
    37 = 'init_failed'
    38 = 'prev_instance_in_memory'
    39 = 'driver_corrupt'
    40 = 'service_key_invalid'
    41 = 'device_not_found'
    42 = 'duplicate_device'
    43 = 'failed_start'
    44 = 'app_stopped'
    45 = 'not_connected'
    47 = 'safe_removal'
    48 = 'blocked_software'
    52 = 'unsigned_driver'
}

function Get-SafeProp {
    param(
        $Obj,
        [string]$Name,
        $Default = $null
    )
    if ($null -eq $Obj) { return $Default }
    if ($Obj -is [System.Collections.IDictionary]) {
        if ($Obj.Contains($Name)) { return $Obj[$Name] }
        return $Default
    }
    $prop = $Obj.PSObject.Properties[$Name]
    if ($null -ne $prop) { return $prop.Value }
    return $Default
}

function Get-CimSafe {
    param(
        [string]$ClassName,
        [string]$Filter = ''
    )
    try {
        if ([string]::IsNullOrWhiteSpace($Filter)) {
            $res = Get-CimInstance -ClassName $ClassName -ErrorAction Stop
        } else {
            $res = Get-CimInstance -ClassName $ClassName -Filter $Filter -ErrorAction Stop
        }
        if ($null -eq $res) { return ,@() }
        return ,@($res)
    } catch {
        return ,@()
    }
}

function Get-RegValueSafe {
    param(
        [string]$Path,
        [string]$Name,
        $Default = $null
    )
    try {
        if (-not (Test-Path -LiteralPath $Path)) { return $Default }
        $item = Get-ItemProperty -LiteralPath $Path -Name $Name -ErrorAction Stop
        $prop = $item.PSObject.Properties[$Name]
        if ($null -eq $prop) { return $Default }
        $val = $prop.Value
        if ($val -is [byte[]]) { return ,$val }
        return $val
    } catch {
        return $Default
    }
}

function ConvertTo-AsciiSafe {
    param([string]$Text)
    if ([string]::IsNullOrEmpty($Text)) { return '' }
    $sb = New-Object System.Text.StringBuilder
    foreach ($ch in $Text.ToCharArray()) {
        $code = [int][char]$ch
        if ($code -ge 32 -and $code -le 126) {
            [void]$sb.Append($ch)
        } elseif ($code -eq 9 -or $code -eq 10 -or $code -eq 13) {
            [void]$sb.Append(' ')
        } else {
            [void]$sb.Append('?')
        }
    }
    return $sb.ToString().Trim()
}

function Protect-TextValue {
    param([string]$Text)
    if ([string]::IsNullOrEmpty($Text)) { return '' }
    $clean = ConvertTo-AsciiSafe -Text $Text
    if (-not $script:Redacted) { return $clean }

    # Scrub colon/hyphen/dot MAC addresses and BSSIDs
    $clean = [regex]::Replace($clean, '(?i)\b([0-9a-f]{2}[:-]){5}[0-9a-f]{2}\b', '<redacted-mac>')
    $clean = [regex]::Replace($clean, '(?i)\b([0-9a-f]{4}\.){2}[0-9a-f]{4}\b', '<redacted-mac>')

    # Scrub local user / volume / Windows user / UNC paths (preserving Win32 \\.\ device paths)
    $clean = [regex]::Replace($clean, '(?i)\b[a-z]:\\(?:users|documents and settings)\\[^\s"''<>|,;)\]}]+', '<redacted-path>')
    $clean = [regex]::Replace($clean, '(?i)(?<![A-Za-z0-9_\\])\\\\(?!\.(?:\\))[a-z0-9._-]+\\[^\s"''<>|,;)\]}]+', '<redacted-path>')
    $clean = [regex]::Replace($clean, '(?i)(?<![A-Za-z0-9_])/(?:Users|Volumes|home|private/var)/[^\s"''<>|,;)\]}]+', '<redacted-path>')

    # Scrub email addresses
    $clean = [regex]::Replace($clean, '(?i)\b[a-z0-9._%+-]+@[a-z0-9.-]+\.[a-z]{2,}\b', '<redacted-email>')

    # Scrub multi-word labeled SSID values and single-token labeled secrets
    $clean = [regex]::Replace($clean, '(?i)\b(ssid)\s*([:=])\s*(?!<redacted)([^,;|"''\r\n]+?)(?=\s+[A-Za-z0-9_]+\s*[:=]|[,;|"''\r\n]|$)', '$1$2<redacted>')
    $clean = [regex]::Replace($clean, '(?i)\b(serial(?:_number)?|sn|bssid|mac|ip|ipv4|ipv6)\s*([:=])\s*(?!<redacted)[^\s,;''"<>|]+', '$1$2<redacted>')

    # Scrub bare IPv6 literals validated via System.Net.IPAddress
    $v6Matches = [regex]::Matches($clean, '(?<![0-9A-Fa-f:])([0-9A-Fa-f:]{2,39}(?:%[A-Za-z0-9._-]+)?)(?![0-9A-Fa-f:])')
    for ($mi = $v6Matches.Count - 1; $mi -ge 0; $mi--) {
        $m = $v6Matches[$mi]
        $tok = $m.Groups[1].Value
        if ($tok.IndexOf(':') -lt 0) { continue }
        $base = $tok.Split('%')[0]
        if ($base.IndexOf('::') -ge 0) {
            if ($base -notmatch '[0-9A-Fa-f]') { continue }
        } else {
            if (($base.Split(':').Length - 1) -lt 4) { continue }
        }
        [System.Net.IPAddress]$parsed = $null
        if ([System.Net.IPAddress]::TryParse($base, [ref]$parsed) -and $parsed.AddressFamily -eq [System.Net.Sockets.AddressFamily]::InterNetworkV6) {
            $clean = $clean.Substring(0, $m.Groups[1].Index) + '<redacted-ip>' + $clean.Substring($m.Groups[1].Index + $m.Groups[1].Length)
        }
    }

    # Scrub bare IPv4 literals while preserving driver/firmware/OS version quads
    $verCtxPattern = '(?i)(?:\b(?:Apple[A-Za-z0-9_]*|Aurora[A-Za-z0-9_]*|AgxWddm|AicHal|Centauri[A-Za-z0-9_]*|DriverVer|version|ver|fw|firmware|build|win11|windows)\s*[=:\s]\s*(?:[0-9.]+\s*->\s*|none\s*->\s*)?|\bv)$'
    $v4Matches = [regex]::Matches($clean, '(?<![\d.A-Za-z_])([1-9]\d{0,2}\.\d{1,3}\.\d{1,3}\.\d{1,3})(?![\d.])')
    for ($mi = $v4Matches.Count - 1; $mi -ge 0; $mi--) {
        $m = $v4Matches[$mi]
        $tok = $m.Groups[1].Value
        [System.Net.IPAddress]$parsed = $null
        if (-not ([System.Net.IPAddress]::TryParse($tok, [ref]$parsed) -and $parsed.AddressFamily -eq [System.Net.Sockets.AddressFamily]::InterNetwork)) {
            continue
        }
        $gIdx = $m.Groups[1].Index
        $prefixStart = [Math]::Max(0, $gIdx - 48)
        $prefix = $clean.Substring($prefixStart, $gIdx - $prefixStart)
        if ($prefix -match $verCtxPattern -and $tok -notmatch '^(192\.168\.|169\.254\.)') {
            continue
        }
        $clean = $clean.Substring(0, $gIdx) + '<redacted-ip>' + $clean.Substring($gIdx + $m.Groups[1].Length)
    }

    # Scrub classic 12-char Apple serial numbers (case-insensitive) and 10-char randomized Apple serials
    $clean = [regex]::Replace($clean, '(?i)\b(?:C02|C07|C1M|C2Q|DLX|DMP|FVF|FVG|FVH|FVW|FX[A-Z]|G0[A-Z]|G8[A-Z]|H0[A-Z]|H2[A-Z]|YM[0-9])[A-HJ-NP-Z0-9]{8,10}\b', '<redacted-serial>')
    $clean = [regex]::Replace($clean, '(?-i)\b(?!(?:WIN11ARM64|SMBIOSBIOS|APPLEAUDIO|AURORAGPU0)\b)(?=[A-Z0-9]{10}\b)(?=(?:[0-9]*[A-Z]){3})(?=(?:[A-Z]*[0-9]){2})[A-HJ-NP-Z0-9]{10}\b', '<redacted-serial>')

    # Scrub long hex calibration blobs (>= 32 contiguous hex chars)
    $clean = [regex]::Replace($clean, '(?i)\b[0-9a-f]{32,}\b', '<redacted-hex>')

    # Scrub hostname and username if present
    if (-not [string]::IsNullOrWhiteSpace($env:COMPUTERNAME) -and $env:COMPUTERNAME.Length -ge 3) {
        $clean = [regex]::Replace($clean, '(?i)\b' + [regex]::Escape($env:COMPUTERNAME) + '\b', '<redacted-host>')
    }
    if (-not [string]::IsNullOrWhiteSpace($env:USERNAME) -and $env:USERNAME.Length -ge 3) {
        $clean = [regex]::Replace($clean, '(?i)\b' + [regex]::Escape($env:USERNAME) + '\b', '<redacted-user>')
    }

    return $clean
}

function Protect-InstanceId {
    param([string]$InstanceId)
    if ([string]::IsNullOrEmpty($InstanceId)) { return '' }
    $clean = ConvertTo-AsciiSafe -Text $InstanceId
    if (-not $script:Redacted) { return $clean }

    # Scrub Bluetooth/BLE 12-hex device MACs (DEV_AABBCCDDEEFF, _AABBCCDDEEFF, &AABBCCDDEEFF)
    $clean = [regex]::Replace($clean, '(?i)(DEV_|_|&)([0-9a-f]{12})(?=[\\&_]|$)', '$1<redacted-mac>')
    $clean = [regex]::Replace($clean, '(?i)\b([0-9a-f]{2}[:-]){5}[0-9a-f]{2}\b', '<redacted-mac>')

    # Scrub serial-bearing third segments on USB/USBSTOR/HID/BTH/BTHENUM/BTHLE/BTHLEDEVICE/STORAGE/SCSI/DISPLAY
    $parts = $clean.Split([char[]]@('\'), [System.StringSplitOptions]::None)
    if ($parts.Length -ge 3) {
        $bus = $parts[0].ToUpperInvariant()
        if ($bus -in @('USB', 'USBSTOR', 'HID', 'BTH', 'BTHENUM', 'BTHLE', 'BTHLEDEVICE', 'STORAGE', 'SCSI', 'DISPLAY', 'WPD')) {
            $tail = $parts[2]
            if ($tail.IndexOf('&') -ge 0) {
                $subParts = $tail.Split([char[]]@('&'), [System.StringSplitOptions]::None)
                for ($i = 0; $i -lt $subParts.Length; $i++) {
                    $sp = $subParts[$i]
                    if ($sp.StartsWith('<redacted')) { continue }
                    if ($sp -match '^(?i)[0-9a-f]{12}$') {
                        $subParts[$i] = '<redacted-mac>'
                    } elseif ($sp -match '(?i)^(?:C02|C07|C1M|C2Q|DLX|DMP|FVF|FVG|FVH|FVW|FX[A-Z]|G0[A-Z]|G8[A-Z]|H0[A-Z]|H2[A-Z]|YM[0-9])[A-HJ-NP-Z0-9]{8,10}$' -or
                              $sp -cmatch '^(?!(?:WIN11ARM64|SMBIOSBIOS|APPLEAUDIO|AURORAGPU0)$)(?=[A-Z0-9]{10}$)(?=(?:[0-9]*[A-Z]){3})(?=(?:[A-Z]*[0-9]){2})[A-HJ-NP-Z0-9]{10}$') {
                        $subParts[$i] = '<redacted-serial>'
                    }
                }
                $parts[2] = ($subParts -join '&')
            } elseif ($tail.Length -gt 4 -and (-not $tail.StartsWith('<redacted'))) {
                $parts[2] = '<redacted-serial>'
            }
            $clean = ($parts -join '\')
        }
    }
    return $clean
}

function Get-ProblemCodeName {
    param([int]$Code)
    if ($script:ProblemCodeNames.ContainsKey($Code)) {
        return $script:ProblemCodeNames[$Code]
    }
    return "problem_$Code"
}

function Format-DateUtc {
    param($DateObj)
    if ($null -eq $DateObj) { return $null }
    try {
        if ($DateObj -is [DateTime]) {
            return $DateObj.ToUniversalTime().ToString('yyyy-MM-ddTHH:mm:ssZ')
        }
        $dt = [DateTime]::Parse([string]$DateObj)
        return $dt.ToUniversalTime().ToString('yyyy-MM-ddTHH:mm:ssZ')
    } catch {
        return $null
    }
}

function Format-ShortDate {
    param($DateObj)
    if ($null -eq $DateObj) { return $null }
    try {
        if ($DateObj -is [DateTime]) {
            return $DateObj.ToString('yyyy-MM-dd')
        }
        $s = [string]$DateObj
        if ($s -match '^(\d{4})(\d{2})(\d{2})') {
            return "$($Matches[1])-$($Matches[2])-$($Matches[3])"
        }
        $dt = [DateTime]::Parse($s)
        return $dt.ToString('yyyy-MM-dd')
    } catch {
        return $null
    }
}

function Resolve-CommitTag {
    param(
        [string]$ExplicitValue,
        [string]$EnvName
    )
    if (-not [string]::IsNullOrWhiteSpace($ExplicitValue)) {
        return (ConvertTo-AsciiSafe -Text $ExplicitValue)
    }
    $envVal = [Environment]::GetEnvironmentVariable($EnvName)
    if (-not [string]::IsNullOrWhiteSpace($envVal)) {
        return (ConvertTo-AsciiSafe -Text $envVal)
    }
    return $null
}

function Test-IsAllowedProblem {
    param(
        [string]$RawInstanceId,
        [string]$RedactedInstanceId,
        [AllowEmptyCollection()]
        [string[]]$Patterns = @()
    )
    if ($null -eq $Patterns -or @($Patterns).Count -eq 0) { return $false }
    foreach ($pat in $Patterns) {
        if ([string]::IsNullOrWhiteSpace($pat)) { continue }
        if ($RawInstanceId -like $pat -or $RedactedInstanceId -like $pat) {
            return $true
        }
    }
    return $false
}

function Test-IsAuroraOrAppleDevice {
    param(
        [string]$InstanceId,
        [string]$Provider,
        [string]$Manufacturer,
        [string]$Service,
        [string]$FriendlyName,
        [string]$InfName
    )
    if ($InstanceId -match '^(?i)(ACPI\\(AURA|NTAS|APPL)|AURORA\\|APPLEBCM\\|PCI\\VEN_106B|PCI\\VEN_14E4|USB\\VID_05AC|HID\\VID_05AC|ROOT\\(APPLE|AURORA))') {
        return $true
    }
    foreach ($field in @($Provider, $Manufacturer, $Service, $FriendlyName, $InfName)) {
        if ([string]::IsNullOrWhiteSpace($field)) { continue }
        if ($field -match '(?i)(Aurora|Apple|Centauri|AicHal|NTAS)') {
            return $true
        }
    }
    return $false
}

function Get-AcpiOemInfo {
    $oemId = $null
    $tableId = $null
    $oemRevision = $null
    $dsdtSocId = $null
    $ssdtSocId = $null
    try {
        $dsdtRoot = 'HKLM:\HARDWARE\ACPI\DSDT'
        if (Test-Path -LiteralPath $dsdtRoot) {
            $oemKeys = @(Get-ChildItem -LiteralPath $dsdtRoot -ErrorAction SilentlyContinue)
            if ($oemKeys.Count -gt 0) {
                $oemId = ConvertTo-AsciiSafe -Text $oemKeys[0].PSChildName
                $subKeys = @(Get-ChildItem -LiteralPath $oemKeys[0].PSPath -ErrorAction SilentlyContinue)
                if ($subKeys.Count -gt 0) {
                    $tableId = ConvertTo-AsciiSafe -Text $subKeys[0].PSChildName
                    $revKeys = @(Get-ChildItem -LiteralPath $subKeys[0].PSPath -ErrorAction SilentlyContinue)
                    if ($revKeys.Count -gt 0) {
                        $oemRevision = ConvertTo-AsciiSafe -Text $revKeys[0].PSChildName
                        if ($oemRevision -match '^0000([68][0-9A-Fa-f]{3})$') {
                            $dsdtSocId = 'T' + $Matches[1].ToUpperInvariant()
                        }
                    }
                }
            }
        }
    } catch {
        # Best effort only
    }
    try {
        $ssdtRoot = 'HKLM:\HARDWARE\ACPI\SSDT'
        if ($null -eq $dsdtSocId -and (Test-Path -LiteralPath $ssdtRoot)) {
            $ssdtOems = @(Get-ChildItem -LiteralPath $ssdtRoot -ErrorAction SilentlyContinue)
            foreach ($so in $ssdtOems) {
                $ssdtTables = @(Get-ChildItem -LiteralPath $so.PSPath -ErrorAction SilentlyContinue)
                foreach ($st in $ssdtTables) {
                    $tName = ConvertTo-AsciiSafe -Text $st.PSChildName
                    if ($tName -match '^(?i)([Tt][0-9]{4})CPU') {
                        $ssdtSocId = $Matches[1].ToUpperInvariant()
                        break
                    }
                }
                if ($null -ne $ssdtSocId) { break }
            }
        }
    } catch {
        # Best effort only
    }
    return [ordered]@{
        oem_id       = $oemId
        table_id     = $tableId
        oem_revision = $oemRevision
        dsdt_soc_id  = $dsdtSocId
        ssdt_soc_id  = $ssdtSocId
    }
}

function Get-DynamicFormFactor {
    param(
        [AllowEmptyCollection()]
        [object[]]$Enclosures = @(),
        [AllowEmptyCollection()]
        [object[]]$Batteries = @(),
        [AllowEmptyCollection()]
        [object[]]$PnpDevices = @()
    )
    $laptopCodes = @(8, 9, 10, 11, 12, 14, 18, 21, 31, 32)
    $imacCodes = @(13)
    $desktopCodes = @(3, 4, 5, 6, 7, 15, 16, 35, 36)

    foreach ($enc in @($Enclosures)) {
        $types = @(Get-SafeProp -Obj $enc -Name 'ChassisTypes' -Default @())
        foreach ($ct in $types) {
            try {
                $code = [int]$ct
                if ($laptopCodes -contains $code) { return 'laptop' }
                if ($imacCodes -contains $code) { return 'imac' }
                if ($desktopCodes -contains $code) { return 'desktop' }
            } catch {
                continue
            }
        }
    }

    if (@($Batteries).Count -gt 0) { return 'laptop' }

    foreach ($dev in @($PnpDevices)) {
        $svc = [string](Get-SafeProp -Obj $dev -Name 'service' -Default '')
        if ($svc -match '^(?i)(AppleSmcBattery|AppleMtpHid|AppleKbdBacklight)$') {
            return 'laptop'
        }
    }

    return 'desktop'
}

function Get-SystemIdentity {
    param(
        [AllowEmptyCollection()]
        [object[]]$PnpDevices = @()
    )
    $csList = Get-CimSafe -ClassName 'Win32_ComputerSystem'
    $cs = if ($csList.Count -gt 0) { $csList[0] } else { $null }

    $cspList = Get-CimSafe -ClassName 'Win32_ComputerSystemProduct'
    $csp = if ($cspList.Count -gt 0) { $cspList[0] } else { $null }

    $bbList = Get-CimSafe -ClassName 'Win32_BaseBoard'
    $bb = if ($bbList.Count -gt 0) { $bbList[0] } else { $null }

    $biosList = Get-CimSafe -ClassName 'Win32_BIOS'
    $bios = if ($biosList.Count -gt 0) { $biosList[0] } else { $null }

    $osList = Get-CimSafe -ClassName 'Win32_OperatingSystem'
    $os = if ($osList.Count -gt 0) { $osList[0] } else { $null }

    $cpuList = Get-CimSafe -ClassName 'Win32_Processor'
    $cpu = if ($cpuList.Count -gt 0) { $cpuList[0] } else { $null }

    $encList = Get-CimSafe -ClassName 'Win32_SystemEnclosure'
    $batList = Get-CimSafe -ClassName 'Win32_Battery'
    $acpiInfo = Get-AcpiOemInfo

    $manufacturer = ConvertTo-AsciiSafe -Text ([string](Get-SafeProp -Obj $cs -Name 'Manufacturer' -Default ''))
    if ([string]::IsNullOrWhiteSpace($manufacturer)) {
        $manufacturer = ConvertTo-AsciiSafe -Text ([string](Get-SafeProp -Obj $bb -Name 'Manufacturer' -Default 'Unknown'))
    }

    $model = ConvertTo-AsciiSafe -Text ([string](Get-SafeProp -Obj $cs -Name 'Model' -Default ''))
    $productName = ConvertTo-AsciiSafe -Text ([string](Get-SafeProp -Obj $csp -Name 'Name' -Default ''))
    if ([string]::IsNullOrWhiteSpace($productName)) {
        $productName = ConvertTo-AsciiSafe -Text ([string](Get-RegValueSafe -Path 'HKLM:\HARDWARE\DESCRIPTION\System\BIOS' -Name 'SystemProductName' -Default $model))
    }
    if ([string]::IsNullOrWhiteSpace($model)) { $model = $productName }

    $boardId = ConvertTo-AsciiSafe -Text ([string](Get-SafeProp -Obj $bb -Name 'Product' -Default ''))
    if ([string]::IsNullOrWhiteSpace($boardId)) {
        $boardId = ConvertTo-AsciiSafe -Text ([string](Get-RegValueSafe -Path 'HKLM:\HARDWARE\DESCRIPTION\System\BIOS' -Name 'BaseBoardProduct' -Default 'Unknown'))
    }

    $cpuName = ConvertTo-AsciiSafe -Text ([string](Get-SafeProp -Obj $cpu -Name 'Name' -Default ''))
    if ([string]::IsNullOrWhiteSpace($cpuName)) {
        $cpuName = ConvertTo-AsciiSafe -Text ([string](Get-RegValueSafe -Path 'HKLM:\HARDWARE\DESCRIPTION\System\CentralProcessor\0' -Name 'ProcessorNameString' -Default 'Unknown'))
    }
    $cpuPartNum = ConvertTo-AsciiSafe -Text ([string](Get-SafeProp -Obj $cpu -Name 'PartNumber' -Default ''))

    # Dynamically derive SoC identifier from SMBIOS Type 4 PartNumber, ACPI DSDT
    # OemRevision / SSDT table IDs, processor name, or live PnP strings.
    $socId = $null
    if (-not [string]::IsNullOrWhiteSpace($cpuPartNum) -and $cpuPartNum -match '\b([Tt][0-9][0-9A-Fa-f]{3})\b') {
        $socId = $Matches[1].ToUpperInvariant()
    }
    if ($null -eq $socId -and $null -ne $acpiInfo.dsdt_soc_id) {
        $socId = [string]$acpiInfo.dsdt_soc_id
    }
    if ($null -eq $socId -and $null -ne $acpiInfo.ssdt_soc_id) {
        $socId = [string]$acpiInfo.ssdt_soc_id
    }
    if ($null -eq $socId) {
        $socCandidates = New-Object System.Collections.Generic.List[string]
        if (-not [string]::IsNullOrWhiteSpace($cpuName)) { [void]$socCandidates.Add($cpuName) }
        if (-not [string]::IsNullOrWhiteSpace($acpiInfo.table_id)) { [void]$socCandidates.Add([string]$acpiInfo.table_id) }
        if (-not [string]::IsNullOrWhiteSpace($boardId)) { [void]$socCandidates.Add($boardId) }
        foreach ($dev in @($PnpDevices)) {
            $fn = [string](Get-SafeProp -Obj $dev -Name 'friendly_name' -Default '')
            if (-not [string]::IsNullOrWhiteSpace($fn)) { [void]$socCandidates.Add($fn) }
        }
        foreach ($cand in $socCandidates) {
            if ($cand -match '\b([Tt][0-9][0-9A-Fa-f]{3})\b') {
                $socId = $Matches[1].ToUpperInvariant()
                break
            }
        }
    }

    $chip = $cpuName
    if ($null -ne $socId -and $chip -notmatch [regex]::Escape($socId)) {
        $chip = "$chip ($socId)"
    }

    $fwVer = ConvertTo-AsciiSafe -Text ([string](Get-SafeProp -Obj $bios -Name 'SMBIOSBIOSVersion' -Default ''))
    if ([string]::IsNullOrWhiteSpace($fwVer)) {
        $fwVer = ConvertTo-AsciiSafe -Text ([string](Get-RegValueSafe -Path 'HKLM:\HARDWARE\DESCRIPTION\System\BIOS' -Name 'BIOSVersion' -Default 'Unknown'))
    }
    $fwDate = Format-ShortDate -DateObj (Get-SafeProp -Obj $bios -Name 'ReleaseDate' -Default $null)

    $osCaption = ConvertTo-AsciiSafe -Text ([string](Get-SafeProp -Obj $os -Name 'Caption' -Default 'Windows'))
    $osVersion = ConvertTo-AsciiSafe -Text ([string](Get-SafeProp -Obj $os -Name 'Version' -Default ''))
    $osBuildNum = ConvertTo-AsciiSafe -Text ([string](Get-SafeProp -Obj $os -Name 'BuildNumber' -Default ''))
    $ubr = Get-RegValueSafe -Path 'HKLM:\SOFTWARE\Microsoft\Windows NT\CurrentVersion' -Name 'UBR' -Default $null
    $osBuild = $osBuildNum
    if (-not [string]::IsNullOrWhiteSpace($osBuildNum) -and $null -ne $ubr) {
        $osBuild = "$osBuildNum.$ubr"
    }
    $osArch = ConvertTo-AsciiSafe -Text ([string](Get-SafeProp -Obj $os -Name 'OSArchitecture' -Default $env:PROCESSOR_ARCHITECTURE))

    $logicalProcs = 0
    $physicalCores = 0
    foreach ($p in @($cpuList)) {
        $lp = Get-SafeProp -Obj $p -Name 'NumberOfLogicalProcessors' -Default 0
        $pc = Get-SafeProp -Obj $p -Name 'NumberOfCores' -Default 0
        if ($null -ne $lp) { $logicalProcs += [int]$lp }
        if ($null -ne $pc) { $physicalCores += [int]$pc }
    }
    if ($logicalProcs -eq 0) {
        try { $logicalProcs = [int]$env:NUMBER_OF_PROCESSORS } catch { $logicalProcs = 0 }
    }

    $lastBootRaw = Get-SafeProp -Obj $os -Name 'LastBootUpTime' -Default $null
    $lastBootUtc = Format-DateUtc -DateObj $lastBootRaw
    $uptimeHours = $null
    if ($null -ne $lastBootRaw) {
        try {
            $dtBoot = if ($lastBootRaw -is [DateTime]) { $lastBootRaw } else { [DateTime]::Parse([string]$lastBootRaw) }
            $span = (Get-Date) - $dtBoot
            $uptimeHours = [Math]::Round($span.TotalHours, 2)
        } catch {
            $uptimeHours = $null
        }
    }

    $formFactor = Get-DynamicFormFactor -Enclosures $encList -Batteries $batList -PnpDevices $PnpDevices

    # NEVER query or emit SMBIOS serial unless -IncludeSerial is explicitly requested
    $serialValue = '<redacted>'
    if (-not $script:Redacted) {
        $rawSerial = ConvertTo-AsciiSafe -Text ([string](Get-SafeProp -Obj $bios -Name 'SerialNumber' -Default ''))
        if ([string]::IsNullOrWhiteSpace($rawSerial)) {
            $rawSerial = ConvertTo-AsciiSafe -Text ([string](Get-SafeProp -Obj $csp -Name 'IdentifyingNumber' -Default 'Unavailable'))
        }
        $serialValue = $rawSerial
    }

    return [ordered]@{
        manufacturer          = $manufacturer
        model                 = $model
        product_name          = $productName
        board_id              = $boardId
        chip                  = $chip
        soc_id                = $socId
        form_factor           = $formFactor
        firmware_version      = $fwVer
        firmware_release_date = $fwDate
        acpi_oem_id           = $acpiInfo.oem_id
        acpi_table_id         = $acpiInfo.table_id
        acpi_oem_revision     = $acpiInfo.oem_revision
        os_caption            = $osCaption
        os_version            = $osVersion
        os_build              = $osBuild
        os_arch               = $osArch
        logical_processors    = $logicalProcs
        physical_cores        = $physicalCores
        uptime_hours          = $uptimeHours
        last_boot_utc         = $lastBootUtc
        serial_number         = $serialValue
        _last_boot_local      = $lastBootRaw
    }
}

function Get-MemoryHealth {
    $csList = Get-CimSafe -ClassName 'Win32_ComputerSystem'
    $cs = if ($csList.Count -gt 0) { $csList[0] } else { $null }

    $osList = Get-CimSafe -ClassName 'Win32_OperatingSystem'
    $os = if ($osList.Count -gt 0) { $osList[0] } else { $null }

    $dimms = Get-CimSafe -ClassName 'Win32_PhysicalMemory'

    [double]$visibleBytes = 0
    $osVisibleKb = Get-SafeProp -Obj $os -Name 'TotalVisibleMemorySize' -Default $null
    $csTotalBytes = Get-SafeProp -Obj $cs -Name 'TotalPhysicalMemory' -Default $null
    if ($null -ne $osVisibleKb -and [double]$osVisibleKb -gt 0) {
        $visibleBytes = [double]$osVisibleKb * 1024.0
    } elseif ($null -ne $csTotalBytes -and [double]$csTotalBytes -gt 0) {
        $visibleBytes = [double]$csTotalBytes
    }

    [double]$freeKb = 0
    $osFreeKb = Get-SafeProp -Obj $os -Name 'FreePhysicalMemory' -Default $null
    if ($null -ne $osFreeKb -and [double]$osFreeKb -gt 0) {
        $freeKb = [double]$osFreeKb
    }

    [double]$installedBytes = 0
    foreach ($d in @($dimms)) {
        $cap = Get-SafeProp -Obj $d -Name 'Capacity' -Default $null
        if ($null -ne $cap -and [double]$cap -gt 0) {
            $installedBytes += [double]$cap
        }
    }

    $visibleMib = [int][Math]::Round($visibleBytes / 1048576.0)
    $visibleGib = [Math]::Round($visibleBytes / 1073741824.0, 2)
    $freeMib = [int][Math]::Round($freeKb / 1024.0)

    $smbiosAvailable = ($installedBytes -gt 0)
    $installedMib = if ($smbiosAvailable) { [int][Math]::Round($installedBytes / 1048576.0) } else { 0 }
    $installedGib = if ($smbiosAvailable) { [Math]::Round($installedBytes / 1073741824.0, 2) } else { 0.0 }

    # Standard physical DRAM capacities (generic hardware tiers, not SKU-specific)
    $ramTiersGib = @(4, 8, 12, 16, 18, 24, 32, 36, 48, 64, 96, 128, 192, 256, 384, 512)
    $nominalTierGib = $visibleGib
    if ($smbiosAvailable) {
        $nominalTierGib = $installedGib
    } else {
        foreach ($tier in $ramTiersGib) {
            if ($visibleGib -le [double]$tier -and ([double]$tier - $visibleGib) -le ([double]$tier * 0.35)) {
                $nominalTierGib = [double]$tier
                break
            }
        }
    }

    $referenceMib = if ($smbiosAvailable -and $installedMib -ge $visibleMib) {
        $installedMib
    } else {
        [int][Math]::Round($nominalTierGib * 1024.0)
    }
    $carveoutLossMib = if ($referenceMib -gt $visibleMib) { $referenceMib - $visibleMib } else { 0 }
    $carveoutLossGib = [Math]::Round($carveoutLossMib / 1024.0, 2)
    $carveoutLossPct = if ($referenceMib -gt 0) {
        [Math]::Round(($carveoutLossMib / [double]$referenceMib) * 100.0, 2)
    } else {
        0.0
    }
    # Capacity-scaled carveout budget: base fixed reservations (GPU local pool +
    # TZ0/TZ1 + hypervisor/firmware) plus 6% proportional headroom (MTE2 tag RAM etc.)
    $expectedBudgetMib = 2048 + [int][Math]::Round($referenceMib * 0.06)

    $flags = New-Object System.Collections.Generic.List[string]
    $status = 'PASS'

    if ($visibleMib -lt 2048) {
        $status = 'FAIL'
        [void]$flags.Add('critical_low_memory')
    } elseif ($visibleMib -lt 4096) {
        if ($status -eq 'PASS') { $status = 'WARN' }
        [void]$flags.Add('low_memory')
    }

    if ($smbiosAvailable) {
        if ($carveoutLossPct -gt 30.0) {
            $status = 'FAIL'
            [void]$flags.Add('severe_carveout_loss')
        } elseif ($carveoutLossMib -gt $expectedBudgetMib -or $carveoutLossPct -gt 20.0) {
            if ($status -eq 'PASS') { $status = 'WARN' }
            [void]$flags.Add('anomalous_carveout_loss')
        }
    } else {
        [void]$flags.Add('smbios_type17_unavailable')
        if ($carveoutLossMib -gt $expectedBudgetMib -or $carveoutLossPct -gt 20.0) {
            if ($status -eq 'PASS') { $status = 'WARN' }
            [void]$flags.Add('estimated_carveout_loss')
        }
    }

    if ($freeMib -gt 0 -and $freeMib -lt 512) {
        if ($status -eq 'PASS') { $status = 'WARN' }
        [void]$flags.Add('low_free_memory')
    }

    $inv = [System.Globalization.CultureInfo]::InvariantCulture
    $summary = if ($smbiosAvailable) {
        [string]::Format($inv, '{0:0.00}/{1:0.00} GiB visible (carveout {2:0.00} GiB / {3:0.00}%, budget {4} MiB, free {5} MiB)', $visibleGib, $installedGib, $carveoutLossGib, $carveoutLossPct, $expectedBudgetMib, $freeMib)
    } else {
        [string]::Format($inv, '{0:0.00} GiB visible (SMBIOS Type 17 absent, est. tier {1:0} GiB, budget {2} MiB, free {3} MiB)', $visibleGib, $nominalTierGib, $expectedBudgetMib, $freeMib)
    }

    return [ordered]@{
        status                     = $status
        total_visible_mib          = $visibleMib
        total_visible_gib          = $visibleGib
        free_mib                   = $freeMib
        installed_smbios_mib       = $installedMib
        installed_smbios_gib       = $installedGib
        smbios_installed_available = $smbiosAvailable
        carveout_loss_mib          = $carveoutLossMib
        carveout_loss_gib          = $carveoutLossGib
        carveout_loss_pct          = $carveoutLossPct
        expected_budget_mib        = $expectedBudgetMib
        nominal_tier_gib           = $nominalTierGib
        flags                      = $flags.ToArray()
        summary                    = $summary
    }
}

function Get-PnpInventory {
    param(
        [AllowEmptyCollection()]
        [string[]]$AllowPatterns = @()
    )
    $entities = Get-CimSafe -ClassName 'Win32_PnPEntity'
    $signedDrivers = Get-CimSafe -ClassName 'Win32_PnPSignedDriver'

    # O(1) lookup table for signed driver metadata keyed by DeviceID
    $signedMap = New-Object 'System.Collections.Generic.Dictionary[string,object]' ([System.StringComparer]::OrdinalIgnoreCase)
    foreach ($sd in @($signedDrivers)) {
        $did = [string](Get-SafeProp -Obj $sd -Name 'DeviceID' -Default '')
        if (-not [string]::IsNullOrWhiteSpace($did) -and (-not $signedMap.ContainsKey($did))) {
            $signedMap[$did] = $sd
        }
    }

    $selectedDevices = New-Object System.Collections.Generic.List[object]
    $problemDevices = New-Object System.Collections.Generic.List[object]
    $problemByCode = [ordered]@{}

    $auroraCount = 0
    $auroraOkCount = 0
    $unwaivedCount = 0
    $waivedCount = 0

    foreach ($ent in @($entities)) {
        $rawId = [string](Get-SafeProp -Obj $ent -Name 'DeviceID' -Default '')
        if ([string]::IsNullOrWhiteSpace($rawId)) { continue }

        $sd = $null
        if ($signedMap.ContainsKey($rawId)) {
            $sd = $signedMap[$rawId]
        }

        $probRaw = Get-SafeProp -Obj $ent -Name 'ConfigManagerErrorCode' -Default 0
        $probCode = 0
        if ($null -ne $probRaw) {
            try { $probCode = [int]$probRaw } catch { $probCode = 0 }
        }

        $friendlyRaw = [string](Get-SafeProp -Obj $ent -Name 'Name' -Default '')
        if ([string]::IsNullOrWhiteSpace($friendlyRaw)) {
            $friendlyRaw = [string](Get-SafeProp -Obj $ent -Name 'Caption' -Default '')
        }
        if ([string]::IsNullOrWhiteSpace($friendlyRaw)) {
            $friendlyRaw = [string](Get-SafeProp -Obj $sd -Name 'FriendlyName' -Default '')
        }
        if ([string]::IsNullOrWhiteSpace($friendlyRaw)) {
            $friendlyRaw = [string](Get-SafeProp -Obj $sd -Name 'DeviceName' -Default 'Unknown Device')
        }

        $pnpClass = ConvertTo-AsciiSafe -Text ([string](Get-SafeProp -Obj $ent -Name 'PNPClass' -Default (Get-SafeProp -Obj $sd -Name 'DeviceClass' -Default 'Unknown')))
        $statusStr = ConvertTo-AsciiSafe -Text ([string](Get-SafeProp -Obj $ent -Name 'Status' -Default ''))
        if ([string]::IsNullOrWhiteSpace($statusStr)) {
            $statusStr = if ($probCode -eq 0) { 'OK' } else { 'Error' }
        }

        $service = ConvertTo-AsciiSafe -Text ([string](Get-SafeProp -Obj $ent -Name 'Service' -Default ''))
        $provider = ConvertTo-AsciiSafe -Text ([string](Get-SafeProp -Obj $sd -Name 'DriverProviderName' -Default ''))
        $manufacturer = ConvertTo-AsciiSafe -Text ([string](Get-SafeProp -Obj $ent -Name 'Manufacturer' -Default (Get-SafeProp -Obj $sd -Name 'Manufacturer' -Default '')))
        if ([string]::IsNullOrWhiteSpace($provider)) { $provider = $manufacturer }

        $driverVersion = ConvertTo-AsciiSafe -Text ([string](Get-SafeProp -Obj $sd -Name 'DriverVersion' -Default ''))
        $driverDate = Format-ShortDate -DateObj (Get-SafeProp -Obj $sd -Name 'DriverDate' -Default $null)
        $infName = ConvertTo-AsciiSafe -Text ([string](Get-SafeProp -Obj $sd -Name 'InfName' -Default ''))

        $isAuroraApple = Test-IsAuroraOrAppleDevice `
            -InstanceId $rawId `
            -Provider $provider `
            -Manufacturer $manufacturer `
            -Service $service `
            -FriendlyName $friendlyRaw `
            -InfName $infName

        if (-not $isAuroraApple -and $probCode -eq 0) {
            continue
        }

        $safeId = Protect-InstanceId -InstanceId $rawId
        $safeName = Protect-TextValue -Text $friendlyRaw
        $allowed = $false
        if ($probCode -ne 0) {
            $allowed = Test-IsAllowedProblem -RawInstanceId $rawId -RedactedInstanceId $safeId -Patterns $AllowPatterns
        }

        $rec = [ordered]@{
            instance_id     = $safeId
            friendly_name   = $safeName
            class           = if ([string]::IsNullOrWhiteSpace($pnpClass)) { 'Unknown' } else { $pnpClass }
            status          = $statusStr
            problem_code    = $probCode
            problem_name    = (Get-ProblemCodeName -Code $probCode)
            service         = if ([string]::IsNullOrWhiteSpace($service)) { $null } else { $service }
            provider        = if ([string]::IsNullOrWhiteSpace($provider)) { $null } else { $provider }
            driver_version  = if ([string]::IsNullOrWhiteSpace($driverVersion)) { $null } else { $driverVersion }
            driver_date     = $driverDate
            inf_name        = if ([string]::IsNullOrWhiteSpace($infName)) { $null } else { $infName }
            is_aurora_apple = $isAuroraApple
            allowed_problem = $allowed
        }

        [void]$selectedDevices.Add($rec)

        if ($isAuroraApple) {
            $auroraCount++
            if ($probCode -eq 0) { $auroraOkCount++ }
        }

        if ($probCode -ne 0) {
            [void]$problemDevices.Add($rec)
            if ($allowed) {
                $waivedCount++
            } else {
                $unwaivedCount++
                $codeKey = [string]$probCode
                if ($problemByCode.Contains($codeKey)) {
                    $problemByCode[$codeKey] = [int]$problemByCode[$codeKey] + 1
                } else {
                    $problemByCode[$codeKey] = 1
                }
            }
        }
    }

    $sortedDevices = @($selectedDevices.ToArray() | Sort-Object -Property @{ Expression = { $_.problem_code -eq 0 } }, @{ Expression = { $_.class } }, @{ Expression = { $_.instance_id } })
    $sortedProblems = @($problemDevices.ToArray() | Sort-Object -Property @{ Expression = { $_.allowed_problem } }, @{ Expression = { $_.problem_code } }, @{ Expression = { $_.instance_id } })

    return [ordered]@{
        total_devices          = @($entities).Count
        aurora_apple_count     = $auroraCount
        aurora_apple_ok_count  = $auroraOkCount
        problem_count          = $sortedProblems.Count
        unwaived_problem_count = $unwaivedCount
        waived_problem_count   = $waivedCount
        problem_counts_by_code = $problemByCode
        allow_problem_patterns = @($AllowPatterns)
        devices                = $sortedDevices
        problem_devices        = $sortedProblems
    }
}

function Get-DisplayGpuCheck {
    param(
        [AllowEmptyCollection()]
        [object[]]$PnpDevices = @()
    )
    $videoControllers = Get-CimSafe -ClassName 'Win32_VideoController'
    $adapters = New-Object System.Collections.Generic.List[object]

    $bestRes = $null
    $bestHz = $null
    $basicOnly = $false
    $nonBasicFound = $false

    foreach ($vc in @($videoControllers)) {
        $vName = Protect-TextValue -Text ([string](Get-SafeProp -Obj $vc -Name 'Name' -Default 'Unknown Display Adapter'))
        $vVer = ConvertTo-AsciiSafe -Text ([string](Get-SafeProp -Obj $vc -Name 'DriverVersion' -Default ''))
        $vStatus = ConvertTo-AsciiSafe -Text ([string](Get-SafeProp -Obj $vc -Name 'Status' -Default 'Unknown'))
        $hRes = Get-SafeProp -Obj $vc -Name 'CurrentHorizontalResolution' -Default $null
        $vRes = Get-SafeProp -Obj $vc -Name 'CurrentVerticalResolution' -Default $null
        $hz = Get-SafeProp -Obj $vc -Name 'CurrentRefreshRate' -Default $null

        $resStr = $null
        if ($null -ne $hRes -and $null -ne $vRes -and [int]$hRes -gt 0 -and [int]$vRes -gt 0) {
            $resStr = ("{0}x{1}" -f [int]$hRes, [int]$vRes)
            if ($null -eq $bestRes) {
                $bestRes = $resStr
                if ($null -ne $hz -and [int]$hz -gt 0) { $bestHz = [int]$hz }
            }
        }

        if ($vName -notmatch '(?i)Microsoft Basic Display') {
            $nonBasicFound = $true
        }

        [void]$adapters.Add([ordered]@{
            name           = $vName
            driver_version = if ([string]::IsNullOrWhiteSpace($vVer)) { $null } else { $vVer }
            status         = $vStatus
            resolution     = $resStr
            refresh_hz     = if ($null -ne $hz -and [int]$hz -gt 0) { [int]$hz } else { $null }
        })
    }

    if ($adapters.Count -gt 0 -and (-not $nonBasicFound)) {
        $basicOnly = $true
    }

    $agxDev = $null
    $extDrivers = New-Object System.Collections.Generic.List[object]
    foreach ($dev in @($PnpDevices)) {
        $svc = [string](Get-SafeProp -Obj $dev -Name 'service' -Default '')
        $iid = [string](Get-SafeProp -Obj $dev -Name 'instance_id' -Default '')
        if (($svc -match '^(?i)AppleAgxWddm$') -or (($iid -match '^(?i)ACPI\\(AURAAGX0|NTAS0024|NTAS6\d{3}|AURA(60|81))') -and ([string]$dev.class -eq 'Display'))) {
            if ($null -eq $agxDev -or $svc -match '^(?i)AppleAgxWddm$') {
                $agxDev = $dev
            }
        } elseif ($svc -match '^(?i)(AppleDisplayExt|AppleDisplayExtIdd)$') {
            [void]$extDrivers.Add([ordered]@{
                service        = $svc
                status         = $dev.status
                problem_code   = $dev.problem_code
                driver_version = $dev.driver_version
            })
        }
    }

    $dwmRunning = $false
    try {
        $dwmProcs = @(Get-Process -Name 'dwm' -ErrorAction SilentlyContinue)
        $dwmRunning = ($dwmProcs.Count -gt 0)
    } catch {
        $dwmRunning = $false
    }

    $agxPresent = ($null -ne $agxDev)
    $agxStatus = if ($agxPresent) { [string]$agxDev.status } else { 'Missing' }
    $agxProblem = if ($agxPresent) { [int]$agxDev.problem_code } else { $null }
    $agxVersion = if ($agxPresent) { $agxDev.driver_version } else { $null }
    $agxInf = if ($agxPresent) { $agxDev.inf_name } else { $null }

    # Offline removal can leave a healthy devnode reporting a deleted OEM INF.
    $missingAgxInf = $false
    if ($agxInf -match '^oem[0-9]+\.inf$' -and $env:SystemRoot) {
        try {
            $infPath = Join-Path $env:SystemRoot "INF\$agxInf"
            $missingAgxInf = -not (Test-Path -LiteralPath $infPath -PathType Leaf -ErrorAction Stop)
        } catch {
            # An inaccessible INF is not evidence of removal.
        }
    }

    $status = 'PASS'
    if ($agxPresent -and $agxProblem -ne 0 -and (-not [bool]$agxDev.allowed_problem)) {
        $status = 'FAIL'
    } elseif ($adapters.Count -eq 0 -and (-not $agxPresent)) {
        $status = 'N/A'
    } elseif ($missingAgxInf -or $basicOnly -or (-not $dwmRunning)) {
        $status = 'WARN'
    }

    $resDisplay = if ($null -ne $bestRes) {
        if ($null -ne $bestHz) { "${bestRes}@${bestHz}Hz" } else { $bestRes }
    } else {
        'resolution unknown'
    }
    $dwmLabel = if ($dwmRunning) { 'DWM running' } else { 'DWM not running' }
    $summary = if ($agxPresent) {
        $vLabel = if ($null -ne $agxVersion) { $agxVersion } else { 'unknown' }
        "AppleAgxWddm $vLabel ($agxStatus, prob=$agxProblem), $resDisplay, $dwmLabel"
    } elseif ($basicOnly) {
        "Microsoft Basic Display only, $resDisplay, $dwmLabel"
    } else {
        "$($adapters.Count) adapter(s), $resDisplay, $dwmLabel"
    }
    if ($missingAgxInf) {
        $summary += "; $agxInf missing, reported version may be stale"
    }

    return [ordered]@{
        status                   = $status
        summary                  = $summary
        agx_present              = $agxPresent
        agx_status               = $agxStatus
        agx_problem_code         = $agxProblem
        agx_version              = $agxVersion
        agx_inf                  = $agxInf
        basic_display_only       = $basicOnly
        dwm_running              = $dwmRunning
        resolution               = $bestRes
        refresh_hz               = $bestHz
        adapters                 = $adapters.ToArray()
        external_display_drivers = $extDrivers.ToArray()
    }
}

function Get-ServiceStartType {
    param(
        [string]$ServiceName,
        [hashtable]$SysDriverMap = @{}
    )
    if ([string]::IsNullOrWhiteSpace($ServiceName)) { return $null }
    $regVal = Get-RegValueSafe -Path ("HKLM:\SYSTEM\CurrentControlSet\Services\$ServiceName") -Name 'Start' -Default $null
    if ($null -ne $regVal) {
        try { return [int]$regVal } catch { }
    }
    if ($SysDriverMap.ContainsKey($ServiceName)) {
        $sm = [string](Get-SafeProp -Obj $SysDriverMap[$ServiceName] -Name 'StartMode' -Default '')
        switch -Regex ($sm) {
            '^(?i)Boot$'     { return 0 }
            '^(?i)System$'   { return 1 }
            '^(?i)Auto$'     { return 2 }
            '^(?i)Manual$'   { return 3 }
            '^(?i)Disabled$' { return 4 }
        }
    }
    return $null
}

function Test-OsVolumeOnInternalNvme {
    param(
        [string]$DriveLetter,
        [bool]$NvmePresent
    )
    if (-not $NvmePresent) { return $false }
    if (Test-Path -LiteralPath 'HKLM:\SYSTEM\CurrentControlSet\Control\MiniNT') {
        return $false
    }
    $letter = $DriveLetter.Trim().TrimEnd('\').TrimEnd(':')
    if (-not [string]::IsNullOrWhiteSpace($letter) -and $null -ne (Get-Command -Name 'Get-Partition' -ErrorAction SilentlyContinue) -and $null -ne (Get-Command -Name 'Get-Disk' -ErrorAction SilentlyContinue)) {
        try {
            $partList = @(Get-Partition -DriveLetter $letter -ErrorAction Stop)
            if ($partList.Count -gt 0) {
                $diskNum = Get-SafeProp -Obj $partList[0] -Name 'DiskNumber' -Default $null
                if ($null -ne $diskNum) {
                    $diskList = @(Get-Disk -Number ([int]$diskNum) -ErrorAction Stop)
                    if ($diskList.Count -gt 0) {
                        $busType = [string](Get-SafeProp -Obj $diskList[0] -Name 'BusType' -Default '')
                        if ($busType -match '^(?i)(USB|File Backed Virtual|Virtual|SD|MMC|Spaces)$') {
                            return $false
                        }
                        return $true
                    }
                }
            }
        } catch {
            # Fall through to CIM check
        }
    }
    try {
        if ($DriveLetter -match '^[A-Za-z]:$') {
            $ld = Get-CimSafe -ClassName 'Win32_LogicalDisk' -Filter ("DeviceID = '$DriveLetter'")
            if ($ld.Count -gt 0) {
                $parts = @(Get-CimAssociatedInstance -InputObject $ld[0] -ResultClassName 'Win32_DiskPartition' -ErrorAction Stop)
                foreach ($p in $parts) {
                    $disks = @(Get-CimAssociatedInstance -InputObject $p -ResultClassName 'Win32_DiskDrive' -ErrorAction Stop)
                    foreach ($d in $disks) {
                        $ifType = [string](Get-SafeProp -Obj $d -Name 'InterfaceType' -Default '')
                        $pnpId = [string](Get-SafeProp -Obj $d -Name 'PNPDeviceID' -Default '')
                        if ($ifType -match '^(?i)USB$' -or $pnpId -match '^(?i)USBSTOR\\') {
                            return $false
                        }
                        return $true
                    }
                }
            }
        }
    } catch {
        # Fail safe on installed non-WinPE Windows when AppleNvme is present
    }
    return $true
}

function Get-StorageNvmeCheck {
    param(
        [AllowEmptyCollection()]
        [object[]]$PnpDevices = @(),
        [string]$DriveLetter = '',
        [hashtable]$SysDriverMap = @{}
    )
    $drive = $DriveLetter
    if ([string]::IsNullOrWhiteSpace($drive)) {
        $drive = if (-not [string]::IsNullOrWhiteSpace($env:SystemDrive)) { $env:SystemDrive } else { 'C:' }
    }
    $drive = $drive.Trim().TrimEnd('\')
    if ($drive.Length -eq 1) { $drive = "${drive}:" }

    $nvmeDev = $null
    $extraStorage = New-Object System.Collections.Generic.List[object]
    foreach ($dev in @($PnpDevices)) {
        $svc = [string](Get-SafeProp -Obj $dev -Name 'service' -Default '')
        $iid = [string](Get-SafeProp -Obj $dev -Name 'instance_id' -Default '')
        if ($svc -match '^(?i)AppleNvme' -or $iid -match '^(?i)ACPI\\NTAS(1000|200[0-9])') {
            if ($null -eq $nvmeDev) { $nvmeDev = $dev }
        } elseif ($svc -match '^(?i)(AuroraUasp|AuroraUsbBot|AppleSdHost)$') {
            [void]$extraStorage.Add([ordered]@{
                service        = $svc
                status         = $dev.status
                problem_code   = $dev.problem_code
                driver_version = $dev.driver_version
            })
        }
    }

    $dirty = $null
    $dirtyState = 'unknown'
    $dirtyErr = $null

    $fsutilCmd = Get-Command -Name 'fsutil.exe' -ErrorAction SilentlyContinue
    if ($null -eq $fsutilCmd) {
        $dirtyErr = 'fsutil_not_found'
    } else {
        try {
            $fsExit = -1
            $prevEap = $ErrorActionPreference
            $ErrorActionPreference = 'Continue'
            try {
                $fsOut = @(& $fsutilCmd.Source dirty query $drive 2>&1)
                $fsExit = $LASTEXITCODE
            } finally {
                $ErrorActionPreference = $prevEap
            }
            $joined = (($fsOut | ForEach-Object { [string]$_ }) -join ' ').Trim()
            if ($joined -match '(?i)\bNOT\s+Dirty\b') {
                $dirty = $false
                $dirtyState = 'clean'
            } elseif ($joined -match '(?i)\bIS\s+Dirty\b') {
                $dirty = $true
                $dirtyState = 'dirty'
            } elseif ($joined -match '(?i)(Access is denied|requires elevation|privilege|Error:\s*5)') {
                $dirty = $null
                $dirtyState = 'unknown'
                $dirtyErr = 'elevation_required'
            } else {
                $dirty = $null
                $dirtyState = 'unknown'
                $dirtyErr = "exit_${fsExit}_unparsed"
            }
        } catch {
            $dirty = $null
            $dirtyState = 'unknown'
            $dirtyErr = 'query_exception'
        }
    }

    $nvmePresent = ($null -ne $nvmeDev)
    $nvmeService = if ($nvmePresent) { $nvmeDev.service } else { $null }
    $nvmeStatus = if ($nvmePresent) { [string]$nvmeDev.status } else { 'Missing' }
    $nvmeProblem = if ($nvmePresent) { [int]$nvmeDev.problem_code } else { $null }
    $nvmeVersion = if ($nvmePresent) { $nvmeDev.driver_version } else { $null }
    $nvmeInf = if ($nvmePresent) { $nvmeDev.inf_name } else { $null }

    # Internal-boot AppleNvmeSart* StartType=0 (Boot) boot-brick guard
    $osOnInternalNvme = Test-OsVolumeOnInternalNvme -DriveLetter $drive -NvmePresent $nvmePresent
    $nvmeStartType = if ($nvmePresent -and (-not [string]::IsNullOrWhiteSpace([string]$nvmeService))) {
        Get-ServiceStartType -ServiceName ([string]$nvmeService) -SysDriverMap $SysDriverMap
    } else {
        $null
    }

    $sartServiceSet = New-Object 'System.Collections.Generic.HashSet[string]' ([System.StringComparer]::OrdinalIgnoreCase)
    try {
        $svcRoot = 'HKLM:\SYSTEM\CurrentControlSet\Services'
        if (Test-Path -LiteralPath $svcRoot) {
            $sartKeys = @(Get-ChildItem -LiteralPath $svcRoot -ErrorAction SilentlyContinue | Where-Object { $_.PSChildName -match '^(?i)AppleNvmeSart\d+$' })
            foreach ($sk in $sartKeys) { [void]$sartServiceSet.Add([string]$sk.PSChildName) }
        }
    } catch {
        # Best effort only
    }
    foreach ($k in $SysDriverMap.Keys) {
        if ([string]$k -match '^(?i)AppleNvmeSart\d+$') { [void]$sartServiceSet.Add([string]$k) }
    }

    $inactiveBootStartSiblings = New-Object System.Collections.Generic.List[string]
    if ($nvmePresent) {
        foreach ($sib in $sartServiceSet) {
            if ($null -ne $nvmeService -and $sib -eq [string]$nvmeService) { continue }
            $sibStart = Get-ServiceStartType -ServiceName $sib -SysDriverMap $SysDriverMap
            if ($null -ne $sibStart -and [int]$sibStart -eq 0) {
                [void]$inactiveBootStartSiblings.Add($sib)
            }
        }
    }

    $storageFlags = New-Object System.Collections.Generic.List[string]
    $status = 'PASS'
    if ($dirty -eq $true) {
        $status = 'FAIL'
    } elseif ($nvmePresent -and $nvmeProblem -ne 0 -and (-not [bool]$nvmeDev.allowed_problem)) {
        $status = 'FAIL'
    } elseif ($dirtyState -eq 'unknown' -or (-not $nvmePresent)) {
        $status = 'WARN'
    }

    if ($nvmePresent -and $osOnInternalNvme -and $null -ne $nvmeStartType -and [int]$nvmeStartType -ne 0) {
        [void]$storageFlags.Add('nvme_boot_start_misconfigured')
        $status = 'FAIL'
    }
    if ($inactiveBootStartSiblings.Count -gt 0) {
        [void]$storageFlags.Add('inactive_nvme_sart_boot_start')
        if ($status -eq 'PASS') { $status = 'WARN' }
    }

    $nvmeDesc = if ($nvmePresent) {
        $svcLabel = if ($null -ne $nvmeService) { $nvmeService } else { 'AppleNvme' }
        $verLabel = if ($null -ne $nvmeVersion) { $nvmeVersion } else { 'unknown' }
        $startTxt = if ($null -ne $nvmeStartType) { ", Start=$nvmeStartType" } else { '' }
        "$svcLabel $verLabel ($nvmeStatus$startTxt)"
    } else {
        'AppleNvme not detected'
    }
    $summary = "$nvmeDesc, $drive $dirtyState"
    if ($null -ne $dirtyErr) {
        $summary = "$summary ($dirtyErr)"
    }
    if ($storageFlags.Count -gt 0) {
        $summary = "$summary [" + ($storageFlags.ToArray() -join ', ') + ']'
    }

    return [ordered]@{
        status                       = $status
        summary                      = $summary
        nvme_present                 = $nvmePresent
        nvme_service                 = $nvmeService
        nvme_status                  = $nvmeStatus
        nvme_problem_code            = $nvmeProblem
        nvme_version                 = $nvmeVersion
        nvme_inf                     = $nvmeInf
        nvme_start_type              = $nvmeStartType
        os_on_internal_nvme          = $osOnInternalNvme
        inactive_boot_start_siblings = $inactiveBootStartSiblings.ToArray()
        flags                        = $storageFlags.ToArray()
        system_drive                 = $drive
        dirty_state                  = $dirtyState
        dirty                        = $dirty
        dirty_check_error            = $dirtyErr
        extra_storage_drivers        = $extraStorage.ToArray()
    }
}

function Get-CentauriWifiInterruptHealth {
    param(
        $BusPnp,
        $WifiPnp,
        [string]$WifiStatus = 'N/A'
    )
    $busRecordPresent = $false
    $busIrqAssigned = $null
    $pcieIrqOn = $null
    $wifiRecordPresent = $false
    $irqTaken = $null
    $irqLive = $null
    $irqOff = $null
    $irqCount = $null
    $pollPasses = $null
    $dataPasses = $null
    $irqLate = $null
    $irqMissed = $null

    if ($null -ne $BusPnp) {
        $busIid = [string](Get-SafeProp -Obj $BusPnp -Name 'instance_id' -Default '')
        if (-not [string]::IsNullOrWhiteSpace($busIid)) {
            $busParamPath = "HKLM:\SYSTEM\CurrentControlSet\Enum\$busIid\Device Parameters"
            $rawBus = Get-RegValueSafe -Path $busParamPath -Name 'AppleCentauriBusStartV1' -Default $null
            if ($null -ne $rawBus -and $rawBus -is [byte[]] -and $rawBus.Length -ge 48) {
                try {
                    $magic = [System.BitConverter]::ToUInt32($rawBus, 0)
                    if ($magic -eq 0x31534243) {
                        $rec10 = [int64][System.BitConverter]::ToUInt32($rawBus, 40)
                        $busRecordPresent = $true
                        $busIrqAssigned = (($rec10 -band 0x200) -ne 0)
                        $pcieIrqOn = (($rec10 -band 0x400) -ne 0)
                    }
                } catch {
                    # Best effort decode only
                }
            }
        }
    }

    if ($null -ne $WifiPnp) {
        $wifiIid = [string](Get-SafeProp -Obj $WifiPnp -Name 'instance_id' -Default '')
        if (-not [string]::IsNullOrWhiteSpace($wifiIid)) {
            $wifiParamPath = "HKLM:\SYSTEM\CurrentControlSet\Enum\$wifiIid\Device Parameters"
            $rawWifi = Get-RegValueSafe -Path $wifiParamPath -Name 'AppleCentauriWifiInterruptV1' -Default $null
            if ($null -ne $rawWifi -and $rawWifi -is [byte[]] -and $rawWifi.Length -ge 28) {
                try {
                    $magic = [System.BitConverter]::ToUInt32($rawWifi, 0)
                    if ($magic -eq 0x31495743) {
                        $r1 = [int64][System.BitConverter]::ToUInt32($rawWifi, 4)
                        $wifiRecordPresent = $true
                        $irqTaken = [int]($r1 -band 0xFF)
                        $irqLive = [int](($r1 -shr 8) -band 0xFF)
                        $irqOff = [int](($r1 -shr 16) -band 0xFF)
                        $irqCount = [uint32][System.BitConverter]::ToUInt32($rawWifi, 8)
                        $pollPasses = [uint32][System.BitConverter]::ToUInt32($rawWifi, 12)
                        $dataPasses = [uint32][System.BitConverter]::ToUInt32($rawWifi, 16)
                        $irqLate = [uint32][System.BitConverter]::ToUInt32($rawWifi, 20)
                        $irqMissed = [uint32][System.BitConverter]::ToUInt32($rawWifi, 24)
                    }
                } catch {
                    # Best effort decode only
                }
            }
        }
    }

    $irqFlags = New-Object System.Collections.Generic.List[string]
    $irqStatus = if ($busRecordPresent -or $wifiRecordPresent) { 'PASS' } else { 'N/A' }

    if ($busRecordPresent -and ((-not [bool]$busIrqAssigned) -or (-not [bool]$pcieIrqOn))) {
        [void]$irqFlags.Add('wifi_polling_fallback')
        $irqStatus = 'WARN'
    }
    if ($wifiRecordPresent) {
        if ([int]$irqOff -eq 1) {
            [void]$irqFlags.Add('wifi_irq_watchdog_tripped')
            $irqStatus = 'WARN'
        }
        if ([int]$irqTaken -eq 0 -or ($WifiStatus -eq 'Up' -and [int]$irqLive -eq 0)) {
            if (-not $irqFlags.Contains('wifi_polling_fallback')) {
                [void]$irqFlags.Add('wifi_polling_fallback')
            }
            $irqStatus = 'WARN'
        }
    }

    return [ordered]@{
        bus_record_present  = $busRecordPresent
        bus_irq_assigned    = $busIrqAssigned
        pcie_irq_on         = $pcieIrqOn
        wifi_record_present = $wifiRecordPresent
        irq_taken           = $irqTaken
        irq_live            = $irqLive
        irq_off             = $irqOff
        irq_count           = $irqCount
        poll_passes         = $pollPasses
        data_passes         = $dataPasses
        irq_late            = $irqLate
        irq_missed          = $irqMissed
        status              = $irqStatus
        flags               = $irqFlags.ToArray()
    }
}

function Get-NetworkingCheck {
    param(
        [AllowEmptyCollection()]
        [object[]]$PnpDevices = @()
    )
    $wifiPnp = $null
    $btPnp = $null
    $centauriBusPnp = $null
    $netServiceByDesc = New-Object 'System.Collections.Generic.Dictionary[string,object]' ([System.StringComparer]::OrdinalIgnoreCase)

    foreach ($dev in @($PnpDevices)) {
        $svc = [string](Get-SafeProp -Obj $dev -Name 'service' -Default '')
        $fn = [string](Get-SafeProp -Obj $dev -Name 'friendly_name' -Default '')
        if ($svc -match '^(?i)(AppleCentauriWifi|AppleBcmWifi)$') {
            $wifiPnp = $dev
        } elseif ($svc -match '^(?i)(AppleCentauriBluetooth|AppleBcmBluetooth)$') {
            $btPnp = $dev
        } elseif ($svc -match '^(?i)AppleCentauriBus$') {
            $centauriBusPnp = $dev
        }
        if (-not [string]::IsNullOrWhiteSpace($fn) -and (-not $netServiceByDesc.ContainsKey($fn))) {
            $netServiceByDesc[$fn] = $dev
        }
    }

    $adapters = New-Object System.Collections.Generic.List[object]
    $hasGetNetAdapter = ($null -ne (Get-Command -Name 'Get-NetAdapter' -ErrorAction SilentlyContinue))
    $hasGetNetIP = ($null -ne (Get-Command -Name 'Get-NetIPAddress' -ErrorAction SilentlyContinue))

    if ($hasGetNetAdapter) {
        try {
            $netAdapters = @(Get-NetAdapter -ErrorAction Stop)
        } catch {
            $netAdapters = @()
        }
        foreach ($na in $netAdapters) {
            $desc = Protect-TextValue -Text ([string](Get-SafeProp -Obj $na -Name 'InterfaceDescription' -Default ''))
            $ifName = Protect-TextValue -Text ([string](Get-SafeProp -Obj $na -Name 'Name' -Default $desc))
            $opStatus = ConvertTo-AsciiSafe -Text ([string](Get-SafeProp -Obj $na -Name 'Status' -Default 'Unknown'))
            $ifIndex = Get-SafeProp -Obj $na -Name 'ifIndex' -Default $null
            $mediaType = [string](Get-SafeProp -Obj $na -Name 'NdisPhysicalMedium' -Default '')
            $rawSpeed = Get-SafeProp -Obj $na -Name 'Speed' -Default $null

            $speedMbps = $null
            if ($null -ne $rawSpeed -and [double]$rawSpeed -gt 0 -and [double]$rawSpeed -lt 1e15) {
                $speedMbps = [Math]::Round(([double]$rawSpeed) / 1000000.0, 1)
            }

            if ($desc -match '(?i)(Bluetooth|Loopback|Virtual|WAN Miniport)') {
                continue
            }
            $kind = 'ethernet'
            if ($mediaType -match '(?i)(Native802_11|Wireless)' -or $desc -match '(?i)(Wi-Fi|WiFi|Wireless|802\.11|Centauri|BCM)' -or $ifName -match '(?i)Wi-Fi') {
                $kind = 'wifi'
            } elseif ($desc -match '(?i)(USB4|Thunderbolt)') {
                $kind = 'usb4'
            }

            $ipv4Up = $false
            $ipv6Up = $false
            if ($hasGetNetIP -and $null -ne $ifIndex) {
                try {
                    $ips = @(Get-NetIPAddress -InterfaceIndex ([int]$ifIndex) -ErrorAction SilentlyContinue)
                    foreach ($ip in $ips) {
                        $fam = [string](Get-SafeProp -Obj $ip -Name 'AddressFamily' -Default '')
                        $addr = [string](Get-SafeProp -Obj $ip -Name 'IPAddress' -Default '')
                        if ($fam -eq 'IPv4' -and $addr -notmatch '^(127\.|169\.254\.)') {
                            $ipv4Up = $true
                        } elseif ($fam -eq 'IPv6' -and $addr -ne '::1') {
                            $ipv6Up = $true
                        }
                    }
                } catch {
                    # Keep defaults
                }
            }

            $drvSvc = $null
            $drvVer = $null
            if ($netServiceByDesc.ContainsKey($desc)) {
                $matched = $netServiceByDesc[$desc]
                $drvSvc = $matched.service
                $drvVer = $matched.driver_version
            } elseif ($kind -eq 'wifi' -and $null -ne $wifiPnp) {
                $drvSvc = $wifiPnp.service
                $drvVer = $wifiPnp.driver_version
            }

            [void]$adapters.Add([ordered]@{
                name            = if ([string]::IsNullOrWhiteSpace($desc)) { $ifName } else { $desc }
                type            = $kind
                status          = $opStatus
                link_speed_mbps = $speedMbps
                ipv4_up         = $ipv4Up
                ipv6_up         = $ipv6Up
                driver_service  = $drvSvc
                driver_version  = $drvVer
            })
        }
    } else {
        # Fallback for WinPE / minimal environments using CIM Win32_NetworkAdapter
        $wmiNics = Get-CimSafe -ClassName 'Win32_NetworkAdapter' -Filter 'PhysicalAdapter = TRUE'
        $wmiCfgs = Get-CimSafe -ClassName 'Win32_NetworkAdapterConfiguration' -Filter 'IPEnabled = TRUE'
        $cfgByIdx = @{}
        foreach ($cfg in @($wmiCfgs)) {
            $idx = Get-SafeProp -Obj $cfg -Name 'Index' -Default $null
            if ($null -ne $idx) { $cfgByIdx[[int]$idx] = $cfg }
        }
        foreach ($nic in @($wmiNics)) {
            $desc = Protect-TextValue -Text ([string](Get-SafeProp -Obj $nic -Name 'Name' -Default ''))
            if ($desc -match '(?i)(Bluetooth|Loopback|Virtual|WAN Miniport)') {
                continue
            }
            $idx = Get-SafeProp -Obj $nic -Name 'Index' -Default $null
            $netEnabled = [bool](Get-SafeProp -Obj $nic -Name 'NetEnabled' -Default $false)
            $rawSpeed = Get-SafeProp -Obj $nic -Name 'Speed' -Default $null
            $speedMbps = if ($null -ne $rawSpeed -and [double]$rawSpeed -gt 0 -and [double]$rawSpeed -lt 1e15) {
                [Math]::Round(([double]$rawSpeed) / 1000000.0, 1)
            } else { $null }
            $kind = if ($desc -match '(?i)(Wi-Fi|WiFi|Wireless|802\.11|Centauri|BCM)') { 'wifi' } else { 'ethernet' }
            $ipv4Up = $false
            $ipv6Up = $false
            if ($null -ne $idx -and $cfgByIdx.ContainsKey([int]$idx)) {
                $addrs = @(Get-SafeProp -Obj $cfgByIdx[[int]$idx] -Name 'IPAddress' -Default @())
                foreach ($a in $addrs) {
                    $s = [string]$a
                    if ($s -match '^\d+\.\d+\.\d+\.\d+$' -and $s -notmatch '^(127\.|169\.254\.)') {
                        $ipv4Up = $true
                    } elseif ($s -match ':' -and $s -ne '::1') {
                        $ipv6Up = $true
                    }
                }
            }
            [void]$adapters.Add([ordered]@{
                name            = $desc
                type            = $kind
                status          = if ($netEnabled) { 'Up' } else { 'Disconnected' }
                link_speed_mbps = $speedMbps
                ipv4_up         = $ipv4Up
                ipv6_up         = $ipv6Up
                driver_service  = Get-SafeProp -Obj $nic -Name 'ServiceName' -Default $null
                driver_version  = $null
            })
        }
    }

    $wifiAdapters = @($adapters.ToArray() | Where-Object { $_.type -eq 'wifi' })
    $ethAdapters = @($adapters.ToArray() | Where-Object { $_.type -eq 'ethernet' -or $_.type -eq 'usb4' })

    $wifiPresent = ($wifiAdapters.Count -gt 0 -or $null -ne $wifiPnp)
    $ethPresent = ($ethAdapters.Count -gt 0)

    $primaryWifi = if ($wifiAdapters.Count -gt 0) {
        $upWifi = @($wifiAdapters | Where-Object { $_.status -eq 'Up' })
        if ($upWifi.Count -gt 0) { $upWifi[0] } else { $wifiAdapters[0] }
    } else { $null }

    $bestAdapter = $null
    $upAdapters = @($adapters.ToArray() | Where-Object { $_.status -eq 'Up' })
    if ($upAdapters.Count -gt 0) {
        $bestAdapter = $upAdapters[0]
    } elseif ($null -ne $primaryWifi) {
        $bestAdapter = $primaryWifi
    } elseif ($adapters.Count -gt 0) {
        $bestAdapter = $adapters[0]
    }

    $wifiStatus = if ($null -ne $primaryWifi) { [string]$primaryWifi.status } elseif ($null -ne $wifiPnp) { [string]$wifiPnp.status } else { 'N/A' }
    $wifiSpeed = if ($null -ne $primaryWifi) { $primaryWifi.link_speed_mbps } else { $null }
    $wifiDriver = if ($null -ne $wifiPnp) { $wifiPnp.service } elseif ($null -ne $primaryWifi) { $primaryWifi.driver_service } else { $null }
    $wifiVersion = if ($null -ne $wifiPnp) { $wifiPnp.driver_version } elseif ($null -ne $primaryWifi) { $primaryWifi.driver_version } else { $null }

    $ipv4Any = (@($adapters.ToArray() | Where-Object { $_.ipv4_up -eq $true }).Count -gt 0)
    $ipv6Any = (@($adapters.ToArray() | Where-Object { $_.ipv6_up -eq $true }).Count -gt 0)

    $btPresent = ($null -ne $btPnp)
    $btDriver = if ($btPresent) { $btPnp.service } else { $null }
    $btStatus = if ($btPresent) { [string]$btPnp.status } else { 'N/A' }
    $btProblem = if ($btPresent) { [int]$btPnp.problem_code } else { $null }

    $wifiInterrupt = $null
    if ($null -ne $wifiDriver -and [string]$wifiDriver -eq 'AppleCentauriWifi') {
        $wifiInterrupt = Get-CentauriWifiInterruptHealth -BusPnp $centauriBusPnp -WifiPnp $wifiPnp -WifiStatus $wifiStatus
    }

    $status = 'N/A'
    if ($wifiPresent -or $ethPresent -or $btPresent) {
        $status = 'PASS'
        if (($null -ne $wifiPnp -and $wifiPnp.problem_code -ne 0 -and (-not [bool]$wifiPnp.allowed_problem)) -or
            ($null -ne $btPnp -and $btPnp.problem_code -ne 0 -and (-not [bool]$btPnp.allowed_problem))) {
            $status = 'FAIL'
        } elseif ($upAdapters.Count -eq 0) {
            $status = 'WARN'
        } elseif ($null -ne $wifiInterrupt -and $wifiInterrupt.status -eq 'WARN') {
            $status = 'WARN'
        }
    }

    $bestType = if ($null -ne $bestAdapter) { [string]$bestAdapter.type } else { 'none' }
    $bestStatus = if ($null -ne $bestAdapter) { [string]$bestAdapter.status } else { 'N/A' }
    $bestSpeed = if ($null -ne $bestAdapter) { $bestAdapter.link_speed_mbps } else { $null }

    $summary = if ($status -eq 'N/A') {
        'No wireless or wired adapters detected'
    } else {
        $speedTxt = if ($null -ne $bestSpeed) { " $bestSpeed Mbps" } else { '' }
        $ipTxt = if ($ipv4Any -and $ipv6Any) { 'IPv4+IPv6' } elseif ($ipv4Any) { 'IPv4' } elseif ($ipv6Any) { 'IPv6' } else { 'no-IP' }
        $btTxt = if ($btPresent) { ", BT $btStatus" } else { '' }
        $irqTxt = ''
        if ($null -ne $wifiInterrupt) {
            if ($wifiInterrupt.status -eq 'WARN') {
                $irqTxt = ', IRQ WARN (' + (@($wifiInterrupt.flags) -join ',') + ')'
            } elseif ($wifiInterrupt.wifi_record_present) {
                $irqTxt = ", GSIV irq=$($wifiInterrupt.irq_count)"
            }
        }
        "$bestType $bestStatus$speedTxt ($ipTxt)$btTxt$irqTxt"
    }

    return [ordered]@{
        status                 = $status
        summary                = $summary
        wifi_present           = $wifiPresent
        wifi_driver            = $wifiDriver
        wifi_version           = $wifiVersion
        wifi_status            = $wifiStatus
        wifi_link_speed_mbps   = $wifiSpeed
        ethernet_present       = $ethPresent
        best_link_type         = $bestType
        best_link_status       = $bestStatus
        best_link_speed_mbps   = $bestSpeed
        ipv4_up                = $ipv4Any
        ipv6_up                = $ipv6Any
        bluetooth_present      = $btPresent
        bluetooth_driver       = $btDriver
        bluetooth_status       = $btStatus
        bluetooth_problem_code = $btProblem
        wifi_interrupt         = $wifiInterrupt
        adapters               = $adapters.ToArray()
    }
}

function Get-AudioSpeakerGuardCheck {
    param(
        [AllowEmptyCollection()]
        [object[]]$PnpDevices = @(),
        [hashtable]$ServiceMap = @{}
    )
    $audioDevices = New-Object System.Collections.Generic.List[object]
    $hasInternalAppleAudio = $false
    $audioProblem = $false

    foreach ($dev in @($PnpDevices)) {
        $svc = [string](Get-SafeProp -Obj $dev -Name 'service' -Default '')
        $iid = [string](Get-SafeProp -Obj $dev -Name 'instance_id' -Default '')
        $cls = [string](Get-SafeProp -Obj $dev -Name 'class' -Default '')

        $isAppleAudio = ($svc -match '^(?i)(AppleAopAudio|AppleMcaAudio|AppleDpAudio|AppleCentauriHfpAudio|AppleBcmBtHfpAudio)$') -or
                        ($iid -match '^(?i)ACPI\\(NTAS0080|NTAS0081|AURA8157|AURA8183)')
        if ($isAppleAudio -or ($cls -eq 'MEDIA' -and [bool]$dev.is_aurora_apple)) {
            [void]$audioDevices.Add([ordered]@{
                service        = $dev.service
                friendly_name  = $dev.friendly_name
                status         = $dev.status
                problem_code   = $dev.problem_code
                driver_version = $dev.driver_version
            })
            if ($svc -match '^(?i)(AppleAopAudio|AppleMcaAudio)$' -or $iid -match '^(?i)ACPI\\(NTAS0080|NTAS0081|AURA8157)') {
                $hasInternalAppleAudio = $true
            }
            if ([int]$dev.problem_code -ne 0 -and (-not [bool]$dev.allowed_problem)) {
                $audioProblem = $true
            }
        }
    }

    # Read optional speaker safety registry parameters from AppleAopAudio / AppleMcaAudio
    $speakerAudibleReg = Get-RegValueSafe -Path 'HKLM:\SYSTEM\CurrentControlSet\Services\AppleAopAudio\Parameters' -Name 'SpeakerAudible' -Default $null
    $sgRequiredReg = Get-RegValueSafe -Path 'HKLM:\SYSTEM\CurrentControlSet\Services\AppleAopAudio\Parameters' -Name 'SpeakerguardRequired' -Default $null

    # Detect AuroraSpeakerGuard (and speakerguardd alias) service state
    $sgServiceName = 'AuroraSpeakerGuard'
    $sgStatus = 'Missing'
    $sgStartType = 'Missing'
    $sgRunning = $false

    foreach ($candName in @('AuroraSpeakerGuard', 'speakerguardd', 'AppleSpeakerGuard')) {
        if ($ServiceMap.ContainsKey($candName)) {
            $svcObj = $ServiceMap[$candName]
            $sgServiceName = [string](Get-SafeProp -Obj $svcObj -Name 'Name' -Default $candName)
            $sgStatus = ConvertTo-AsciiSafe -Text ([string](Get-SafeProp -Obj $svcObj -Name 'State' -Default 'Unknown'))
            $sgStartType = ConvertTo-AsciiSafe -Text ([string](Get-SafeProp -Obj $svcObj -Name 'StartMode' -Default 'Unknown'))
            $sgRunning = ($sgStatus -eq 'Running')
            break
        }
    }

    $speakerHwPresent = $hasInternalAppleAudio
    $audioPresent = ($audioDevices.Count -gt 0)
    $safetyWarning = $false
    $safetyMessage = $null
    $status = 'N/A'

    if ($speakerHwPresent) {
        if (-not $sgRunning) {
            $safetyWarning = $true
            $safetyMessage = "SAFETY WARNING: Apple speaker audio device detected without AuroraSpeakerGuard running (state=$sgStatus)"
            $status = 'FAIL'
        } elseif ($audioProblem) {
            $status = 'FAIL'
        } else {
            $status = 'PASS'
        }
    } elseif ($audioPresent) {
        $status = if ($audioProblem) { 'FAIL' } else { 'PASS' }
        if ($sgStatus -eq 'Missing') { $sgStatus = 'N/A' }
    } else {
        $status = 'N/A'
        if ($sgStatus -eq 'Missing') { $sgStatus = 'N/A' }
    }

    $summary = if (-not $audioPresent) {
        'N/A (no Apple audio devices detected)'
    } elseif ($speakerHwPresent) {
        if ($safetyWarning) {
            $safetyMessage
        } else {
            "$($audioDevices.Count) Apple audio device(s), $sgServiceName $sgStatus"
        }
    } else {
        "$($audioDevices.Count) non-speaker Apple audio device(s), SpeakerGuard N/A"
    }

    return [ordered]@{
        status                    = $status
        summary                   = $summary
        audio_present             = $audioPresent
        speaker_hardware_present  = $speakerHwPresent
        speaker_guard_service     = $sgServiceName
        speaker_guard_status      = $sgStatus
        speaker_guard_running     = $sgRunning
        speaker_guard_start_type  = $sgStartType
        safety_warning            = $safetyWarning
        safety_message            = $safetyMessage
        speaker_audible_reg       = $speakerAudibleReg
        speakerguard_required_reg = $sgRequiredReg
        audio_devices             = $audioDevices.ToArray()
    }
}

function Get-PlatformSubsystemsCheck {
    param(
        [AllowEmptyCollection()]
        [object[]]$PnpDevices = @(),
        [hashtable]$SysDriverMap = @{}
    )
    $groups = [ordered]@{
        input        = @{
            pnp_regex = '^(?i)(AppleMtpHid|AppleSpi3Diag|AppleSpiHid|AppleKbdBacklight|AppleMesaBio)$'
            svc_names = @('AppleMtpHid', 'AppleSpi3Diag', 'AppleSpiHid', 'AppleKbdBacklight', 'AppleMesaBio')
        }
        usb_typec    = @{
            pnp_regex = '^(?i)(AppleTypeC|AppleUsb4|AppleUsb4Net|AppleXhciAffinity|AuroraUasp|AuroraUsbBot)$'
            svc_names = @('AppleTypeC', 'AppleUsb4', 'AppleUsb4Net', 'AppleXhciAffinity', 'AuroraUasp', 'AuroraUsbBot')
        }
        smc_power    = @{
            pnp_regex = '^(?i)(AppleSmc|AppleSmcGpio|AppleSmcSensors|AppleSmcButtons|AppleSmcBattery|AppleCpuFreq.*Pep|ApplePmp|AppleTso|AppleSepAttest|AppleSerial|AppleAopSensors|AppleDart|AppleTpmCrb|AicHal)$'
            svc_names = @('ApplePmp', 'AppleTso', 'AppleSmc', 'AppleSmcGpio', 'AppleSmcSensors', 'AppleSmcButtons', 'AppleSmcBattery', 'AppleSepAttest', 'AppleAopSensors', 'AicHal')
        }
        media_codecs = @{
            pnp_regex = '^(?i)(AppleJpeg|AppleProRes|AppleScaler|AppleAne|AppleAvd|AppleAve|AppleIsp)$'
            svc_names = @('AppleJpeg', 'AppleProRes', 'AppleScaler', 'AppleAne', 'AppleAvd', 'AppleAve', 'AppleIsp')
        }
    }

    $result = [ordered]@{
        status = 'N/A'
    }
    $anyPresent = $false
    $anyFailed = $false
    $anyWarned = $false

    foreach ($groupKey in $groups.Keys) {
        $spec = $groups[$groupKey]
        $devList = New-Object System.Collections.Generic.List[object]
        $svcList = New-Object System.Collections.Generic.List[object]
        $seenServices = New-Object 'System.Collections.Generic.HashSet[string]' ([System.StringComparer]::OrdinalIgnoreCase)
        $groupFailed = $false
        $groupWarned = $false

        foreach ($dev in @($PnpDevices)) {
            $svc = [string](Get-SafeProp -Obj $dev -Name 'service' -Default '')
            if ($svc -match $spec.pnp_regex) {
                [void]$seenServices.Add($svc)
                [void]$devList.Add([ordered]@{
                    service         = $svc
                    friendly_name   = $dev.friendly_name
                    status          = $dev.status
                    problem_code    = $dev.problem_code
                    driver_version  = $dev.driver_version
                    allowed_problem = $dev.allowed_problem
                })
                if ([int]$dev.problem_code -ne 0 -and (-not [bool]$dev.allowed_problem)) {
                    $groupFailed = $true
                }
            }
        }

        if ($groupKey -eq 'smc_power') {
            # Dynamically discover all AppleCpuFreq*Pep boot-start services from
            # Win32_SystemDriver and HKLM:\SYSTEM\CurrentControlSet\Services.
            $pepSet = New-Object 'System.Collections.Generic.HashSet[string]' ([System.StringComparer]::OrdinalIgnoreCase)
            foreach ($k in $SysDriverMap.Keys) {
                if ([string]$k -match '^(?i)AppleCpuFreq.*Pep$') {
                    [void]$pepSet.Add([string]$k)
                }
            }
            try {
                $svcRoot = 'HKLM:\SYSTEM\CurrentControlSet\Services'
                if (Test-Path -LiteralPath $svcRoot) {
                    $pepRegKeys = @(Get-ChildItem -LiteralPath $svcRoot -ErrorAction SilentlyContinue | Where-Object { $_.PSChildName -match '^(?i)AppleCpuFreq.*Pep$' })
                    foreach ($pk in $pepRegKeys) {
                        [void]$pepSet.Add([string]$pk.PSChildName)
                    }
                }
            } catch {
                # Best effort only
            }

            $pepCandidates = New-Object System.Collections.Generic.List[object]
            foreach ($pepName in @($pepSet | Sort-Object)) {
                if ($seenServices.Contains($pepName)) { continue }
                $sd = if ($SysDriverMap.ContainsKey($pepName)) { $SysDriverMap[$pepName] } else { $null }
                $state = ConvertTo-AsciiSafe -Text ([string](Get-SafeProp -Obj $sd -Name 'State' -Default ''))
                $startMode = ConvertTo-AsciiSafe -Text ([string](Get-SafeProp -Obj $sd -Name 'StartMode' -Default ''))

                if ([string]::IsNullOrWhiteSpace($state)) {
                    $state = 'Unknown'
                    $scCmd = Get-Command -Name 'sc.exe' -ErrorAction SilentlyContinue
                    if ($null -ne $scCmd) {
                        try {
                            $prevEap = $ErrorActionPreference
                            $ErrorActionPreference = 'Continue'
                            try {
                                $scOut = @(& $scCmd.Source query $pepName 2>&1 | ForEach-Object { [string]$_ })
                            } finally {
                                $ErrorActionPreference = $prevEap
                            }
                            $scJoined = ($scOut -join ' ')
                            if ($scJoined -match '(?i)STATE\s*:\s*\d+\s+RUNNING\b') {
                                $state = 'Running'
                            } elseif ($scJoined -match '(?i)STATE\s*:\s*\d+\s+STOPPED\b') {
                                $state = 'Stopped'
                            }
                        } catch {
                            $state = 'Unknown'
                        }
                    }
                }

                $pepKey = "HKLM:\SYSTEM\CurrentControlSet\Services\$pepName"
                $regStart = Get-ServiceStartType -ServiceName $pepName -SysDriverMap $SysDriverMap
                if ([string]::IsNullOrWhiteSpace($startMode) -or $startMode -eq 'Unknown') {
                    if ($null -ne $regStart) {
                        switch ([int]$regStart) {
                            0 { $startMode = 'Boot' }
                            1 { $startMode = 'System' }
                            2 { $startMode = 'Auto' }
                            3 { $startMode = 'Manual' }
                            4 { $startMode = 'Disabled' }
                            default { $startMode = 'Unknown' }
                        }
                    } else {
                        $startMode = 'Unknown'
                    }
                }

                $entryStatus = Get-RegValueSafe -Path $pepKey -Name 'EntryStatus' -Default $null
                if ($null -eq $entryStatus) {
                    $entryStatus = Get-RegValueSafe -Path $pepKey -Name 'EntryTraceStatus' -Default $null
                }
                $entryPhase = Get-RegValueSafe -Path $pepKey -Name 'EntryPhase' -Default $null
                $adtOppMask = Get-RegValueSafe -Path $pepKey -Name 'AdtOppDomainMask' -Default $null

                $entryStatusInt = $null
                if ($null -ne $entryStatus) {
                    try { $entryStatusInt = [int]$entryStatus } catch { $entryStatusInt = $null }
                }
                $adtOppMaskInt = $null
                if ($null -ne $adtOppMask) {
                    try { $adtOppMaskInt = [int]$adtOppMask } catch { $adtOppMaskInt = $null }
                }

                [void]$pepCandidates.Add([ordered]@{
                    name           = $pepName
                    state          = $state
                    start_mode     = $startMode
                    reg_start      = $regStart
                    entry_phase    = $entryPhase
                    entry_status   = $entryStatusInt
                    adt_opp_mask   = $adtOppMaskInt
                })
            }

            # If at least one non-disabled PEP service exists, skip historical disabled keys
            $hasEnabledPep = (@($pepCandidates.ToArray() | Where-Object { $_.reg_start -ne 4 }).Count -gt 0)
            foreach ($pc in @($pepCandidates.ToArray())) {
                if ($hasEnabledPep -and $pc.reg_start -eq 4) { continue }
                [void]$seenServices.Add([string]$pc.name)
                $svcFlags = New-Object System.Collections.Generic.List[string]
                $svcHealth = 'PASS'
                if ($pc.state -ne 'Running') {
                    if ($null -ne $pc.entry_status -and $pc.entry_status -ne 0) {
                        $svcHealth = 'FAIL'
                        [void]$svcFlags.Add('cpufreq_pep_entry_failed')
                        $groupFailed = $true
                    } else {
                        $svcHealth = 'WARN'
                        [void]$svcFlags.Add('cpufreq_pep_not_running')
                        $groupWarned = $true
                    }
                } else {
                    if ($pc.start_mode -ne 'Boot') {
                        $svcHealth = 'WARN'
                        [void]$svcFlags.Add('cpufreq_pep_not_boot_start')
                        $groupWarned = $true
                    }
                    if ($null -ne $pc.entry_status -and $pc.entry_status -ne 0) {
                        $svcHealth = 'WARN'
                        [void]$svcFlags.Add('cpufreq_pep_nonzero_entry_status')
                        $groupWarned = $true
                    }
                    if ($null -ne $pc.adt_opp_mask -and $pc.adt_opp_mask -eq 0) {
                        $svcHealth = 'WARN'
                        [void]$svcFlags.Add('cpufreq_pep_empty_adt_opp_mask')
                        $groupWarned = $true
                    }
                }
                [void]$svcList.Add([ordered]@{
                    name                = $pc.name
                    state               = $pc.state
                    start_mode          = $pc.start_mode
                    entry_phase         = $pc.entry_phase
                    entry_trace_status  = $pc.entry_status
                    adt_opp_domain_mask = $pc.adt_opp_mask
                    health              = $svcHealth
                    flags               = $svcFlags.ToArray()
                })
            }
        }

        foreach ($svcName in $spec.svc_names) {
            if ($SysDriverMap.ContainsKey($svcName) -and (-not $seenServices.Contains($svcName))) {
                $sd = $SysDriverMap[$svcName]
                $state = ConvertTo-AsciiSafe -Text ([string](Get-SafeProp -Obj $sd -Name 'State' -Default 'Unknown'))
                $startMode = ConvertTo-AsciiSafe -Text ([string](Get-SafeProp -Obj $sd -Name 'StartMode' -Default 'Unknown'))
                [void]$svcList.Add([ordered]@{
                    name       = [string](Get-SafeProp -Obj $sd -Name 'Name' -Default $svcName)
                    state      = $state
                    start_mode = $startMode
                })
            }
        }

        $groupPresent = ($devList.Count -gt 0 -or $svcList.Count -gt 0)
        $groupStatus = if (-not $groupPresent) {
            'N/A'
        } elseif ($groupFailed) {
            'FAIL'
        } elseif ($groupWarned) {
            'WARN'
        } else {
            'PASS'
        }

        if ($groupPresent) { $anyPresent = $true }
        if ($groupFailed) { $anyFailed = $true }
        if ($groupWarned) { $anyWarned = $true }

        $result[$groupKey] = [ordered]@{
            status   = $groupStatus
            devices  = $devList.ToArray()
            services = $svcList.ToArray()
        }
    }

    $result['status'] = if ($anyFailed) { 'FAIL' } elseif ($anyWarned) { 'WARN' } elseif ($anyPresent) { 'PASS' } else { 'N/A' }
    return $result
}

function Get-PowerCfgSleepStates {
    $available = New-Object System.Collections.Generic.List[string]
    $unavailable = New-Object System.Collections.Generic.List[string]
    $powercfgAvailable = $false

    $cmd = Get-Command -Name 'powercfg.exe' -ErrorAction SilentlyContinue
    if ($null -ne $cmd) {
        try {
            $exitCode = -1
            $prevEap = $ErrorActionPreference
            $ErrorActionPreference = 'Continue'
            try {
                $lines = @(& $cmd.Source /a 2>&1 | ForEach-Object { [string]$_ })
                $exitCode = $LASTEXITCODE
            } finally {
                $ErrorActionPreference = $prevEap
            }
            if ($exitCode -eq 0 -and $lines.Count -gt 0) {
                $powercfgAvailable = $true
                $section = 'none'
                foreach ($line in $lines) {
                    if ($line -match '(?i)sleep states are available on this system') {
                        $section = 'avail'
                        continue
                    }
                    if ($line -match '(?i)sleep states are not available on this system') {
                        $section = 'unavail'
                        continue
                    }
                    # Top-level state entries are indented by ~4 spaces (reasons are indented 8+)
                    if ($section -ne 'none' -and $line -match '^\s{2,6}(\S.*)$') {
                        $entry = ConvertTo-AsciiSafe -Text $Matches[1]
                        $token = $null
                        if ($entry -match '(?i)S0 Low Power Idle') {
                            $token = 'S0ix'
                        } elseif ($entry -match '(?i)Standby\s*\(S3\)') {
                            $token = 'S3'
                        } elseif ($entry -match '(?i)^Hibernate\b') {
                            $token = 'Hibernate'
                        } elseif ($entry -match '(?i)^Fast Startup\b') {
                            $token = 'FastStartup'
                        } elseif ($entry -match '(?i)^Hybrid Sleep\b') {
                            $token = 'HybridSleep'
                        } elseif ($entry -match '(?i)Standby\s*\(S1\)') {
                            $token = 'S1'
                        } elseif ($entry -match '(?i)Standby\s*\(S2\)') {
                            $token = 'S2'
                        }
                        if ($null -ne $token) {
                            if ($section -eq 'avail' -and (-not $available.Contains($token))) {
                                [void]$available.Add($token)
                            } elseif ($section -eq 'unavail' -and (-not $unavailable.Contains($token))) {
                                [void]$unavailable.Add($token)
                            }
                        }
                    }
                }
            }
        } catch {
            $powercfgAvailable = $false
        }
    }

    $availArr = $available.ToArray()
    $unavailArr = $unavailable.ToArray()

    return [ordered]@{
        powercfg_available = $powercfgAvailable
        sleep_states       = [ordered]@{
            available              = $availArr
            unavailable            = $unavailArr
            s0ix_supported         = ($availArr -contains 'S0ix')
            s3_supported           = ($availArr -contains 'S3')
            hibernate_supported    = ($availArr -contains 'Hibernate')
            fast_startup_supported = ($availArr -contains 'FastStartup')
        }
    }
}

function Invoke-WinEventSafe {
    param(
        [hashtable]$FilterHashtable,
        [System.Collections.Generic.List[string]]$ErrorList,
        [string]$Label
    )
    try {
        $evts = @(Get-WinEvent -FilterHashtable $FilterHashtable -ErrorAction Stop)
        return ,$evts
    } catch {
        $fqid = ''
        $msg = ''
        if ($null -ne $_.FullyQualifiedErrorId) { $fqid = [string]$_.FullyQualifiedErrorId }
        if ($null -ne $_.Exception -and $null -ne $_.Exception.Message) { $msg = [string]$_.Exception.Message }
        if ($fqid -match 'NoMatchingEventsFound' -or $msg -match '(?i)No events were found') {
            return ,@()
        }
        [void]$ErrorList.Add("${Label}: event_log_query_failed")
        return ,@()
    }
}

function Get-StabilityPowerCheck {
    param(
        [int]$WindowHours,
        [bool]$UseSinceBoot,
        $LastBootLocal
    )
    $now = Get-Date
    $windowMode = 'hours'
    $windowStart = $now.AddHours(-1 * $WindowHours)

    if ($UseSinceBoot -and $null -ne $LastBootLocal) {
        try {
            $dtBoot = if ($LastBootLocal -is [DateTime]) { $LastBootLocal } else { [DateTime]::Parse([string]$LastBootLocal) }
            $windowStart = $dtBoot
            $windowMode = 'since_boot'
        } catch {
            $windowMode = 'hours'
        }
    }

    $logErrors = New-Object System.Collections.Generic.List[string]
    $recentEvents = New-Object System.Collections.Generic.List[object]

    $id41 = 0
    $id1001 = 0
    $id6008 = 0
    $id4101 = 0
    $wheaCount = 0

    $hasGetWinEvent = ($null -ne (Get-Command -Name 'Get-WinEvent' -ErrorAction SilentlyContinue))
    if (-not $hasGetWinEvent) {
        [void]$logErrors.Add('Get-WinEvent_unavailable')
    } else {
        $sysEvents = Invoke-WinEventSafe `
            -FilterHashtable @{ LogName = 'System'; StartTime = $windowStart; Id = @(41, 1001, 6008, 4101) } `
            -ErrorList $logErrors `
            -Label 'SystemCriticalTdr'

        foreach ($ev in @($sysEvents)) {
            $eid = [int](Get-SafeProp -Obj $ev -Name 'Id' -Default 0)
            $prov = ConvertTo-AsciiSafe -Text ([string](Get-SafeProp -Obj $ev -Name 'ProviderName' -Default 'Unknown'))
            $lvl = ConvertTo-AsciiSafe -Text ([string](Get-SafeProp -Obj $ev -Name 'LevelDisplayName' -Default 'Unknown'))
            $ts = Format-DateUtc -DateObj (Get-SafeProp -Obj $ev -Name 'TimeCreated' -Default $null)

            $counted = $false
            if ($eid -eq 41 -and $prov -eq 'Microsoft-Windows-Kernel-Power') {
                $id41++
                $counted = $true
            } elseif ($eid -eq 1001 -and $prov -match '^(?i)(Microsoft-Windows-WER-SystemErrorReporting|BugCheck)$') {
                $id1001++
                $counted = $true
            } elseif ($eid -eq 6008 -and $prov -match '^(?i)(EventLog|Microsoft-Windows-EventLog)$') {
                $id6008++
                $counted = $true
            } elseif ($eid -eq 4101 -and $prov -eq 'Display') {
                $id4101++
                $counted = $true
            }

            if ($counted -and $recentEvents.Count -lt 15) {
                [void]$recentEvents.Add([ordered]@{
                    time_utc = $ts
                    id       = $eid
                    provider = $prov
                    level    = $lvl
                })
            }
        }

        $wheaEvents = Invoke-WinEventSafe `
            -FilterHashtable @{ LogName = 'System'; StartTime = $windowStart; ProviderName = 'Microsoft-Windows-WHEA-Logger' } `
            -ErrorList $logErrors `
            -Label 'SystemWhea'

        foreach ($ev in @($wheaEvents)) {
            $wheaCount++
            if ($recentEvents.Count -lt 15) {
                [void]$recentEvents.Add([ordered]@{
                    time_utc = (Format-DateUtc -DateObj (Get-SafeProp -Obj $ev -Name 'TimeCreated' -Default $null))
                    id       = [int](Get-SafeProp -Obj $ev -Name 'Id' -Default 0)
                    provider = 'Microsoft-Windows-WHEA-Logger'
                    level    = ConvertTo-AsciiSafe -Text ([string](Get-SafeProp -Obj $ev -Name 'LevelDisplayName' -Default 'Unknown'))
                })
            }
        }
    }

    $critTotal = $id41 + $id1001 + $id6008
    $powerInfo = Get-PowerCfgSleepStates

    $status = 'PASS'
    if ($critTotal -gt 0 -or $wheaCount -gt 0 -or $id4101 -gt 0) {
        $status = 'FAIL'
    } elseif ($logErrors.Count -gt 0) {
        $status = 'WARN'
    }

    $sleepList = @($powerInfo.sleep_states.available)
    $sleepTxt = if ($sleepList.Count -gt 0) { $sleepList -join ', ' } else { 'none' }
    $winLabel = if ($windowMode -eq 'since_boot') { 'since_boot' } else { "${WindowHours}h" }
    $summary = "Events($winLabel): $critTotal crit (41=$id41,1001=$id1001,6008=$id6008), $wheaCount WHEA, $id4101 TDR; sleep: $sleepTxt"

    return [ordered]@{
        status                  = $status
        summary                 = $summary
        window_mode             = $windowMode
        window_hours            = if ($windowMode -eq 'hours') { $WindowHours } else { $null }
        window_start_utc        = (Format-DateUtc -DateObj $windowStart)
        critical_bugcheck_count = $critTotal
        event_id_41_count       = $id41
        event_id_1001_count     = $id1001
        event_id_6008_count     = $id6008
        whea_count              = $wheaCount
        display_tdr_count       = $id4101
        log_access_errors       = $logErrors.ToArray()
        recent_events           = $recentEvents.ToArray()
        powercfg_available      = $powerInfo.powercfg_available
        sleep_states            = $powerInfo.sleep_states
    }
}

function Build-Verdict {
    param(
        $Memory,
        $Pnp,
        $DisplayGpu,
        $StorageNvme,
        $Networking,
        $AudioGuard,
        $PlatformSubs,
        $StabilityPower
    )
    $failures = New-Object System.Collections.Generic.List[string]
    $warnings = New-Object System.Collections.Generic.List[string]

    if ([int]$Pnp.unwaived_problem_count -gt 0) {
        [void]$failures.Add("PnP: $($Pnp.unwaived_problem_count) unwaived device(s) with Problem != 0")
    }
    if ($Memory.status -eq 'FAIL') {
        [void]$failures.Add("Memory: $($Memory.summary)")
    } elseif ($Memory.status -eq 'WARN') {
        [void]$warnings.Add("Memory: $($Memory.summary)")
    }
    if ($DisplayGpu.status -eq 'FAIL') {
        [void]$failures.Add("Display/GPU: $($DisplayGpu.summary)")
    } elseif ($DisplayGpu.status -eq 'WARN') {
        [void]$warnings.Add("Display/GPU: $($DisplayGpu.summary)")
    }
    if ($StorageNvme.dirty -eq $true -or $StorageNvme.status -eq 'FAIL') {
        [void]$failures.Add("Storage/NVMe: $($StorageNvme.summary)")
    } elseif ($StorageNvme.status -eq 'WARN') {
        [void]$warnings.Add("Storage/NVMe: $($StorageNvme.summary)")
    }
    if ($Networking.status -eq 'FAIL') {
        [void]$failures.Add("Networking: $($Networking.summary)")
    } elseif ($Networking.status -eq 'WARN') {
        [void]$warnings.Add("Networking: $($Networking.summary)")
    }
    if ([bool]$AudioGuard.safety_warning -or $AudioGuard.status -eq 'FAIL') {
        [void]$failures.Add("Audio/SpeakerGuard: $($AudioGuard.summary)")
    } elseif ($AudioGuard.status -eq 'WARN') {
        [void]$warnings.Add("Audio/SpeakerGuard: $($AudioGuard.summary)")
    }
    if ($PlatformSubs.status -eq 'FAIL') {
        [void]$failures.Add('Platform subsystems: one or more Aurora/Apple platform drivers or boot services failed')
    } elseif ($PlatformSubs.status -eq 'WARN') {
        [void]$warnings.Add('Platform subsystems: one or more non-PnP boot services reported warnings (check AppleCpuFreqPep)')
    }
    if ([int]$StabilityPower.critical_bugcheck_count -gt 0 -or [int]$StabilityPower.whea_count -gt 0 -or [int]$StabilityPower.display_tdr_count -gt 0) {
        [void]$failures.Add("Stability: $($StabilityPower.summary)")
    } elseif ($StabilityPower.status -eq 'WARN') {
        [void]$warnings.Add("Stability: $($StabilityPower.summary)")
    }

    $overall = if ($failures.Count -gt 0) { 'FAIL' } else { 'PASS' }
    $exitCode = if ($failures.Count -gt 0) { 1 } else { 0 }

    return [ordered]@{
        status           = $overall
        strict_exit_code = $exitCode
        failures         = $failures.ToArray()
        warnings         = $warnings.ToArray()
    }
}

function Write-ReportConsole {
    param(
        $Report,
        [bool]$Compact
    )
    $sys = $Report.system
    $mem = $Report.memory
    $pnp = $Report.pnp
    $subs = $Report.subsystems
    $vrd = $Report.verdict

    if (-not $Report.redacted) {
        Write-Output '[WARN] Unredacted mode active (-IncludeSerial): do NOT paste raw output publicly.'
    }

    Write-Output ("=== Glass Bring-Up Doctor (schema v{0}) ===" -f $Report.schema_version)
    Write-Output ("System      : {0} | Board: {1} | Chip: {2} | Form: {3}" -f $sys.model, $sys.board_id, $sys.chip, $sys.form_factor)
    Write-Output ("OS/Firmware : {0} ({1} {2}) | FW: {3}" -f $sys.os_caption, $sys.os_build, $sys.os_arch, $sys.firmware_version)
    Write-Output ("Memory      : [{0}] {1}" -f $mem.status, $mem.summary)
    Write-Output ("PnP         : {0} Aurora/Apple OK ({1} total), {2} unwaived err, {3} waived" -f $pnp.aurora_apple_ok_count, $pnp.aurora_apple_count, $pnp.unwaived_problem_count, $pnp.waived_problem_count)
    Write-Output ("Display/GPU : [{0}] {1}" -f $subs.display_gpu.status, $subs.display_gpu.summary)
    Write-Output ("Storage/NVMe: [{0}] {1}" -f $subs.storage_nvme.status, $subs.storage_nvme.summary)
    Write-Output ("Networking  : [{0}] {1}" -f $subs.networking.status, $subs.networking.summary)
    Write-Output ("Audio/Guard : [{0}] {1}" -f $subs.audio_speaker_guard.status, $subs.audio_speaker_guard.summary)
    Write-Output ("Platform    : [{0}] input={1} usb_typec={2} smc_power={3} media_codecs={4}" -f `
        $subs.platform_subsystems.status,
        $subs.platform_subsystems.input.status,
        $subs.platform_subsystems.usb_typec.status,
        $subs.platform_subsystems.smc_power.status,
        $subs.platform_subsystems.media_codecs.status)
    $platSvcsSummary = New-Object System.Collections.Generic.List[string]
    foreach ($grpKey in @('input', 'usb_typec', 'smc_power', 'media_codecs')) {
        $grpObj = Get-SafeProp -Obj $subs.platform_subsystems -Name $grpKey -Default $null
        if ($null -eq $grpObj) { continue }
        foreach ($psvc in @(Get-SafeProp -Obj $grpObj -Name 'services' -Default @())) {
            $sn = [string](Get-SafeProp -Obj $psvc -Name 'name' -Default '')
            $st = [string](Get-SafeProp -Obj $psvc -Name 'state' -Default 'Unknown')
            $sm = [string](Get-SafeProp -Obj $psvc -Name 'start_mode' -Default 'Unknown')
            $hl = Get-SafeProp -Obj $psvc -Name 'health' -Default $null
            if ($null -ne $hl) {
                [void]$platSvcsSummary.Add("$sn=$st/$sm[$hl]")
            } else {
                [void]$platSvcsSummary.Add("$sn=$st/$sm")
            }
        }
    }
    if ($platSvcsSummary.Count -gt 0) {
        Write-Output ("BootServices: {0}" -f ($platSvcsSummary.ToArray() -join ', '))
    }
    Write-Output ("Stability   : [{0}] {1}" -f $subs.stability_power.status, $subs.stability_power.summary)

    if (-not $Compact) {
        if ($platSvcsSummary.Count -gt 0) {
            Write-Output ''
            Write-Output '--- Non-PnP / Boot-Start Services ---'
            foreach ($grpKey in @('input', 'usb_typec', 'smc_power', 'media_codecs')) {
                $grpObj = Get-SafeProp -Obj $subs.platform_subsystems -Name $grpKey -Default $null
                if ($null -eq $grpObj) { continue }
                foreach ($psvc in @(Get-SafeProp -Obj $grpObj -Name 'services' -Default @())) {
                    $sn = [string](Get-SafeProp -Obj $psvc -Name 'name' -Default '')
                    $st = [string](Get-SafeProp -Obj $psvc -Name 'state' -Default 'Unknown')
                    $sm = [string](Get-SafeProp -Obj $psvc -Name 'start_mode' -Default 'Unknown')
                    $hl = Get-SafeProp -Obj $psvc -Name 'health' -Default 'INFO'
                    $es = Get-SafeProp -Obj $psvc -Name 'entry_trace_status' -Default $null
                    $om = Get-SafeProp -Obj $psvc -Name 'adt_opp_domain_mask' -Default $null
                    $extra = ''
                    if ($null -ne $es) { $extra += " entry_status=$es" }
                    if ($null -ne $om) { $extra += " opp_mask=$om" }
                    Write-Output ("[{0}] {1} | state={2} | start={3}{4}" -f $hl, $sn, $st, $sm, $extra)
                }
            }
        }
        if (@($pnp.problem_devices).Count -gt 0) {
            Write-Output ''
            Write-Output '--- PnP Problem Devices (Problem != 0) ---'
            foreach ($pd in @($pnp.problem_devices)) {
                $tag = if ([bool]$pd.allowed_problem) { '[WAIVED]' } else { '[ERROR]' }
                $pdSvc = if ($null -ne $pd.service) { [string]$pd.service } else { '-' }
                $pdVer = if ($null -ne $pd.driver_version) { [string]$pd.driver_version } else { '-' }
                Write-Output ("{0} Problem={1} ({2}) | {3} | {4} | svc={5} | ver={6}" -f `
                    $tag,
                    $pd.problem_code,
                    $pd.problem_name,
                    $pd.instance_id,
                    $pd.friendly_name,
                    $pdSvc,
                    $pdVer)
            }
        }

        Write-Output ''
        Write-Output '--- Aurora / Apple Driver Inventory ---'
        foreach ($d in @($pnp.devices)) {
            if (-not [bool]$d.is_aurora_apple) { continue }
            $dSvc = if ($null -ne $d.service) { [string]$d.service } else { '-' }
            $dVer = if ($null -ne $d.driver_version) { [string]$d.driver_version } else { '-' }
            $dInf = if ($null -ne $d.inf_name) { [string]$d.inf_name } else { '-' }
            Write-Output ("[{0}] prob={1} | {2} | svc={3} | ver={4} | inf={5} | {6}" -f `
                $d.status,
                $d.problem_code,
                $d.instance_id,
                $dSvc,
                $dVer,
                $dInf,
                $d.friendly_name)
        }
    }

    if (@($vrd.warnings).Count -gt 0) {
        Write-Output ''
        foreach ($w in @($vrd.warnings)) {
            Write-Output "[WARN] $w"
        }
    }
    if (@($vrd.failures).Count -gt 0) {
        Write-Output ''
        foreach ($f in @($vrd.failures)) {
            Write-Output "[FAIL] $f"
        }
    }
    Write-Output ("VERDICT: {0}" -f $vrd.status)
}

# --- Main Execution ---
$pnp = Get-PnpInventory -AllowPatterns $AllowProblemIds

# Query services and system drivers once into case-insensitive hashtables
$serviceMap = @{}
$services = Get-CimSafe -ClassName 'Win32_Service'
foreach ($svc in $services) {
    $sname = [string](Get-SafeProp -Obj $svc -Name 'Name' -Default '')
    if (-not [string]::IsNullOrWhiteSpace($sname)) {
        $serviceMap[$sname] = $svc
    }
}

$sysDriverMap = @{}
$sysDrivers = Get-CimSafe -ClassName 'Win32_SystemDriver'
foreach ($drv in $sysDrivers) {
    $dname = [string](Get-SafeProp -Obj $drv -Name 'Name' -Default '')
    if (-not [string]::IsNullOrWhiteSpace($dname)) {
        $sysDriverMap[$dname] = $drv
    }
}

$system = Get-SystemIdentity -PnpDevices $pnp.devices
$lastBootLocal = $system['_last_boot_local']
$system.Remove('_last_boot_local')

$memory = Get-MemoryHealth
$displayGpu = Get-DisplayGpuCheck -PnpDevices $pnp.devices
$storageNvme = Get-StorageNvmeCheck -PnpDevices $pnp.devices -DriveLetter $SystemDrive -SysDriverMap $sysDriverMap
$networking = Get-NetworkingCheck -PnpDevices $pnp.devices
$audioGuard = Get-AudioSpeakerGuardCheck -PnpDevices $pnp.devices -ServiceMap $serviceMap
$platformSubs = Get-PlatformSubsystemsCheck -PnpDevices $pnp.devices -SysDriverMap $sysDriverMap
$stabilityPower = Get-StabilityPowerCheck -WindowHours $EventWindowHours -UseSinceBoot ([bool]$SinceBoot) -LastBootLocal $lastBootLocal

$verdict = Build-Verdict `
    -Memory $memory `
    -Pnp $pnp `
    -DisplayGpu $displayGpu `
    -StorageNvme $storageNvme `
    -Networking $networking `
    -AudioGuard $audioGuard `
    -PlatformSubs $platformSubs `
    -StabilityPower $stabilityPower

$report = [ordered]@{
    schema_version = $script:SchemaVersion
    tool           = $script:ToolName
    captured_utc   = (Get-Date).ToUniversalTime().ToString('yyyy-MM-ddTHH:mm:ssZ')
    redacted       = $script:Redacted
    metadata       = [ordered]@{
        commits = [ordered]@{
            glass = (Resolve-CommitTag -ExplicitValue $GlassCommit -EnvName 'AURORA_GLASS_SHA')
            aura  = (Resolve-CommitTag -ExplicitValue $AuraCommit -EnvName 'AURORA_AURA_SHA')
            mu    = (Resolve-CommitTag -ExplicitValue $MuCommit -EnvName 'AURORA_MU_SHA')
            mesa  = (Resolve-CommitTag -ExplicitValue $MesaCommit -EnvName 'AURORA_MESA_SHA')
        }
        notes   = (Protect-TextValue -Text $Notes)
    }
    system         = $system
    memory         = $memory
    pnp            = $pnp
    subsystems     = [ordered]@{
        display_gpu         = $displayGpu
        storage_nvme        = $storageNvme
        networking          = $networking
        audio_speaker_guard = $audioGuard
        platform_subsystems = $platformSubs
        stability_power     = $stabilityPower
    }
    verdict        = $verdict
}

if (-not [string]::IsNullOrWhiteSpace($OutJson)) {
    $outFull = $ExecutionContext.SessionState.Path.GetUnresolvedProviderPathFromPSPath($OutJson)
    $parentDir = [System.IO.Path]::GetDirectoryName($outFull)
    if (-not [string]::IsNullOrWhiteSpace($parentDir) -and (-not (Test-Path -LiteralPath $parentDir))) {
        [void](New-Item -ItemType Directory -Path $parentDir -Force)
    }
    $jsonText = $report | ConvertTo-Json -Depth 10
    $utf8NoBom = New-Object System.Text.UTF8Encoding($false)
    [System.IO.File]::WriteAllText($outFull, $jsonText + "`n", $utf8NoBom)
}

Write-ReportConsole -Report $report -Compact ([bool]$SummaryOnly)

if ($Strict -and [int]$verdict.strict_exit_code -ne 0) {
    exit 1
}
exit 0
