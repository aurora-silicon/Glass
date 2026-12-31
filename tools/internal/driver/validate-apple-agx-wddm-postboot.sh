#!/bin/zsh
# SPDX-License-Identifier: MIT
# Read-only, bounded post-boot acceptance for the current AppleAgxWddm candidate.
set -euo pipefail

script_dir=${0:A:h}
project_dir=${script_dir:h:h:h}
program=${0:t}
parser=$script_dir/parse-apple-agx-wddm-postboot.py
expected_version=0.1.325.0
d3d11_backend=${AGX_WDDM_D3D11_BACKEND-native}
timeout_seconds=60
out_dir=
memory_probe=
qdc_probe=
d3d11_probe=
vulkan_probe=

usage() {
    print -u2 "usage: $program --memory-probe TARGET.exe --qdc-probe TARGET.exe"
    print -u2 "          --d3d11-probe TARGET.exe --vulkan-probe TARGET.exe"
    print -u2 "          [--expected-version 0.1.325.0] [--d3d11-backend native|triton]"
    print -u2 "          [--timeout-seconds 60] [--out-dir HOST_DIRECTORY]"
    print -u2 ""
    print -u2 "All executable paths are existing absolute paths on Windows."
    print -u2 "The Vulkan executable must be vkcompute; the D3D11 executable must"
    print -u2 "support --system-hardware. Defaults to native AuroraD3D11.dll;"
    print -u2 "set AGX_WDDM_D3D11_BACKEND=triton or --d3d11-backend triton for"
    print -u2 "the legacy Triton/DXVK stack. Nothing is pushed, installed, restarted,"
    print -u2 "enabled, disabled, or written to the target by this harness."
}

die() {
    print -u2 -- "postboot: $*"
    exit 2
}

while (( $# > 0 )); do
    case $1 in
        --memory-probe)
            (( $# >= 2 )) || die "--memory-probe needs a value"
            memory_probe=$2
            shift 2
            ;;
        --qdc-probe)
            (( $# >= 2 )) || die "--qdc-probe needs a value"
            qdc_probe=$2
            shift 2
            ;;
        --d3d11-probe)
            (( $# >= 2 )) || die "--d3d11-probe needs a value"
            d3d11_probe=$2
            shift 2
            ;;
        --vulkan-probe)
            (( $# >= 2 )) || die "--vulkan-probe needs a value"
            vulkan_probe=$2
            shift 2
            ;;
        --expected-version)
            (( $# >= 2 )) || die "--expected-version needs a value"
            expected_version=$2
            shift 2
            ;;
        --d3d11-backend)
            (( $# >= 2 )) || die "--d3d11-backend needs a value"
            d3d11_backend=$2
            shift 2
            ;;
        --timeout-seconds)
            (( $# >= 2 )) || die "--timeout-seconds needs a value"
            timeout_seconds=$2
            shift 2
            ;;
        --out-dir)
            (( $# >= 2 )) || die "--out-dir needs a value"
            out_dir=$2
            shift 2
            ;;
        -h|--help)
            usage
            exit 0
            ;;
        *)
            usage
            die "unknown argument: $1"
            ;;
    esac
done

[[ -n $memory_probe ]] || die "--memory-probe is required"
[[ -n $qdc_probe ]] || die "--qdc-probe is required"
[[ -n $d3d11_probe ]] || die "--d3d11-probe is required"
[[ -n $vulkan_probe ]] || die "--vulkan-probe is required"
[[ -f $parser ]] || die "missing parser: $parser"
[[ $expected_version == <->.<->.<->.<-> ]] || die "invalid expected version"
case $d3d11_backend in
    native|triton) ;;
    *) die "AGX_WDDM_D3D11_BACKEND / --d3d11-backend must be native or triton (got: $d3d11_backend)" ;;
esac
[[ $timeout_seconds == <-> ]] || die "timeout must be an integer"
(( timeout_seconds >= 5 && timeout_seconds <= 180 )) ||
    die "timeout must be between 5 and 180 seconds"

# A deliberately narrow alphabet makes each value safe both as a quoted
# PowerShell literal and as ProcessStartInfo.FileName.  Probe deployment is a
# separate operation; this harness accepts paths and never performs it.
validate_target_exe() {
    local value=$1
    print -r -- "$value" |
        LC_ALL=C grep -Eq '^[A-Za-z]:\\[A-Za-z0-9_.() -]+(\\[A-Za-z0-9_.() -]+)*\.exe$' ||
        die "unsafe or non-absolute target executable path: $value"
}
validate_target_exe "$memory_probe"
validate_target_exe "$qdc_probe"
validate_target_exe "$d3d11_probe"
validate_target_exe "$vulkan_probe"

if [[ -z $out_dir ]]; then
    out_dir=$project_dir/build/agxw-postboot-$(date -u +%Y%m%dT%H%M%SZ)
fi
[[ ! -e $out_dir ]] || die "host evidence directory already exists: $out_dir"
mkdir -p -- "$out_dir"
out_dir=${out_dir:A}

print "AppleAgxWddm .235 read-only post-boot validation (d3d11_backend=$d3d11_backend)"
print "evidence=$out_dir"
abg windows ping | tee "$out_dir/ping.txt"

state_ps=$(
    print -r -- "\$d3d11Backend = '$d3d11_backend'"
    cat <<'POWERSHELL'
$ErrorActionPreference = 'Stop'
$instance = 'ACPI\NTAS0024\0'
$devices = @(Get-PnpDevice -PresentOnly | Where-Object InstanceId -eq $instance)
Write-Output ("STATE_DEVICE_COUNT={0}" -f $devices.Count)
if ($devices.Count -ne 1) { throw "expected one present NTAS0024 device" }
$device = $devices[0]
$problem = if ($null -eq $device.Problem) { 0 } else { [int]$device.Problem }
$version = (Get-PnpDeviceProperty -InstanceId $instance -KeyName DEVPKEY_Device_DriverVersion).Data
$serviceName = (Get-PnpDeviceProperty -InstanceId $instance -KeyName DEVPKEY_Device_Service).Data
$driverKey = (Get-PnpDeviceProperty -InstanceId $instance -KeyName DEVPKEY_Device_Driver).Data
$class = Get-ItemProperty -LiteralPath ("HKLM:\SYSTEM\CurrentControlSet\Control\Class\" + $driverKey)
$service = Get-Service -Name AppleAgxWddm
$systemDriver = Get-CimInstance Win32_SystemDriver -Filter "Name='AppleAgxWddm'"
$umd = @($class.UserModeDriverName)
$umdUnique = @($umd | Sort-Object -Unique)
$installed = @($class.InstalledDisplayDrivers)
if ($d3d11Backend -eq 'native') {
    $expectedInstalled = 'AuroraD3D11'
    $requiredUmdFiles = @(
        'AuroraD3D11.dll', 'vulkan_asahi.dll', 'asahi_d3dkmt_icd.json'
    )
    $forbiddenUmdFiles = @(
        'AuroraD3D11Triton.dll', 'dxvk_d3d11.dll', 'dxvk_dxgi.dll'
    )
} else {
    $expectedInstalled = 'AuroraD3D11Triton'
    $requiredUmdFiles = @(
        'AuroraD3D11Triton.dll', 'dxvk_d3d11.dll', 'dxvk_dxgi.dll',
        'vulkan_asahi.dll', 'asahi_d3dkmt_icd.json'
    )
    $forbiddenUmdFiles = @(
        'AuroraD3D11.dll'
    )
}
$umdPath = if ($umd.Count -ge 3) { [string]$umd[2] } elseif ($umd.Count -gt 0) { [string]$umd[0] } else { '' }
$driverStore = if ($umdPath) { Split-Path -Parent $umdPath } else { '' }
$d3d12Path = if ($umd.Count -ge 4) { [string]$umd[3] } else { '' }
$d3d12Triad = @('AuroraD3D12.dll', 'AuroraD3D12_arm64.dll', 'AuroraD3D12_ec.dll')
$d3d12Leaf = if ($d3d12Path) { Split-Path -Leaf $d3d12Path } else { '' }
$d3d12TriadRegistered = ($umd.Count -eq 4) -and ($d3d12Leaf -ieq 'AuroraD3D12.dll')
$d3d12LegacyRegistered = ($umd.Count -eq 4) -and ($d3d12Leaf -ieq 'd3d12agx_umd.dll')
$d3d12FilesOk = $false
if ($driverStore) {
    if ($d3d12TriadRegistered) {
        $d3d12FilesOk = ((Split-Path -Parent $d3d12Path) -ieq $driverStore) -and
            (@($d3d12Triad | Where-Object {
                -not (Test-Path -LiteralPath (Join-Path $driverStore $_) -PathType Leaf)
            }).Count -eq 0)
    } elseif ($d3d12LegacyRegistered) {
        $d3d12FilesOk = ((Split-Path -Parent $d3d12Path) -ieq $driverStore) -and
            (Test-Path -LiteralPath (Join-Path $driverStore 'd3d12agx_umd.dll') -PathType Leaf)
    } elseif ($umd.Count -eq 3) {
        $d3d12FilesOk = (@(($d3d12Triad + @('d3d12agx_umd.dll')) | Where-Object {
            Test-Path -LiteralPath (Join-Path $driverStore $_) -PathType Leaf
        }).Count -eq 0)
    }
}
$unifiedSentinel = ($umd.Count -gt 0) -and ([string]$umd[0] -ieq 'AgxwNoUmd.dll')
$umdSlotsOk = $false
if ($umd.Count -eq 3 -or $umd.Count -eq 4) {
    $slot0Ok = $unifiedSentinel -or ([string]$umd[0] -ieq $umdPath)
    $slot12Ok = ([string]$umd[1] -ieq $umdPath) -and ([string]$umd[2] -ieq $umdPath)
    $slot3Ok = ($umd.Count -eq 3) -or $d3d12TriadRegistered -or $d3d12LegacyRegistered
    $umdSlotsOk = $slot0Ok -and $slot12Ok -and $slot3Ok
}
$forbiddenAbsent = $driverStore -and
    (@($forbiddenUmdFiles | Where-Object {
        Test-Path -LiteralPath (Join-Path $driverStore $_) -PathType Leaf
    }).Count -eq 0)
$umdFilesOk = $driverStore -and $forbiddenAbsent -and
    (@($requiredUmdFiles | Where-Object {
        -not (Test-Path -LiteralPath (Join-Path $driverStore $_) -PathType Leaf)
    }).Count -eq 0)
$installedOk = $false
if ($installed.Count -eq $umd.Count -and ($installed.Count -eq 3 -or $installed.Count -eq 4)) {
    $inst0Ok = ($unifiedSentinel -and ($installed[0] -ceq 'AgxwNoUmd')) -or
        ((-not $unifiedSentinel) -and ($installed[0] -ceq $expectedInstalled))
    $inst12Ok = ($installed[1] -ceq $expectedInstalled) -and ($installed[2] -ceq $expectedInstalled)
    $inst3Ok = ($installed.Count -eq 3) -or
        ($d3d12TriadRegistered -and ($installed[3] -ceq 'AuroraD3D12')) -or
        ($d3d12LegacyRegistered -and ($installed[3] -ceq 'd3d12agx_umd'))
    $installedOk = $inst0Ok -and $inst12Ok -and $inst3Ok
}
$vkPath = [string]$class.VulkanDriverName
$vkManifestOk = $false
if ($vkPath -and (Test-Path -LiteralPath $vkPath -PathType Leaf)) {
    $vk = Get-Content -LiteralPath $vkPath -Raw | ConvertFrom-Json
    $vkManifestOk = (Split-Path -Parent $vkPath) -ieq $driverStore -and
        [string]$vk.ICD.library_path -ceq '.\vulkan_asahi.dll' -and
        (Test-Path -LiteralPath (Join-Path $driverStore 'vulkan_asahi.dll') -PathType Leaf)
}
$vkMachineOk = $false
$vkMachineKey = Get-Item 'HKLM:\SOFTWARE\Khronos\Vulkan\Drivers' -ErrorAction SilentlyContinue
if ($null -ne $vkMachineKey) {
    foreach ($name in $vkMachineKey.GetValueNames()) {
        if ($name -ieq $vkPath -and [int]$vkMachineKey.GetValue($name) -eq 0) {
            $vkMachineOk = $true
        }
    }
}
Write-Output ("STATE_D3D11_BACKEND={0}" -f $d3d11Backend)
Write-Output ("STATE_DEVICE_STATUS={0}" -f $device.Status)
Write-Output ("STATE_DEVICE_PROBLEM={0}" -f $problem)
Write-Output ("STATE_DEVICE_VERSION={0}" -f $version)
Write-Output ("STATE_DEVICE_SERVICE={0}" -f $serviceName)
Write-Output ("STATE_SERVICE_STATUS={0}" -f $service.Status)
Write-Output ("STATE_SYSTEM_DRIVER_STATUS={0}" -f $systemDriver.State)
Write-Output ("STATE_UMD_COUNT={0}" -f $umd.Count)
Write-Output ("STATE_UMD_UNIQUE_COUNT={0}" -f $umdUnique.Count)
Write-Output ("STATE_UMD_BASENAME={0}" -f $(if ($umdPath) { Split-Path -Leaf $umdPath } else { '' }))
Write-Output ("STATE_UMD_PATH={0}" -f $umdPath)
Write-Output ("STATE_UMD_SLOTS_OK={0}" -f [int][bool]$umdSlotsOk)
Write-Output ("STATE_INSTALLED_DISPLAY_DRIVERS_OK={0}" -f [int][bool]$installedOk)
Write-Output ("STATE_UMD_FILES_OK={0}" -f [int][bool]$umdFilesOk)
Write-Output ("STATE_UMD_FORBIDDEN_FILES_ABSENT={0}" -f [int][bool]$forbiddenAbsent)
Write-Output ("STATE_D3D12_PATH={0}" -f $d3d12Path)
Write-Output ("STATE_D3D12_FILES_OK={0}" -f [int][bool]$d3d12FilesOk)
Write-Output ("STATE_VULKAN_PATH={0}" -f $vkPath)
Write-Output ("STATE_VULKAN_MANIFEST_OK={0}" -f [int][bool]$vkManifestOk)
Write-Output ("STATE_VULKAN_MACHINE_REGISTRATION_OK={0}" -f [int][bool]$vkMachineOk)
POWERSHELL
)
abg windows ps --slow "$state_ps" | tee "$out_dir/state.txt"

run_probe() {
    local target=$1
    local arguments=$2
    local output=$3
    local require_system_runtime=$4
    local probe_ps

    probe_ps=$(cat <<POWERSHELL
\$ErrorActionPreference = 'Stop'
\$target = '$target'
\$arguments = '$arguments'
\$timeoutSeconds = $timeout_seconds
if (-not (Test-Path -LiteralPath \$target -PathType Leaf)) {
    Write-Output 'AGXW_POSTBOOT_PROCESS_TIMED_OUT=0'
    Write-Output 'AGXW_POSTBOOT_PROCESS_EXIT=127'
    return
}
if ($require_system_runtime -eq 1) {
    \$probeDirectory = Split-Path -Parent \$target
    \$siblingRuntime = (Test-Path -LiteralPath (Join-Path \$probeDirectory 'd3d11.dll')) -or
        (Test-Path -LiteralPath (Join-Path \$probeDirectory 'dxgi.dll'))
    Write-Output ("AGXW_POSTBOOT_D3D_SIBLING_RUNTIME={0}" -f [int][bool]\$siblingRuntime)
    if (\$siblingRuntime) {
        Write-Output 'AGXW_POSTBOOT_PROCESS_TIMED_OUT=0'
        Write-Output 'AGXW_POSTBOOT_PROCESS_EXIT=126'
        return
    }
}
\$start = New-Object System.Diagnostics.ProcessStartInfo
\$start.FileName = \$target
\$start.Arguments = \$arguments
\$start.WorkingDirectory = Split-Path -Parent \$target
\$start.UseShellExecute = \$false
\$start.CreateNoWindow = \$true
\$start.RedirectStandardOutput = \$true
\$start.RedirectStandardError = \$true
\$process = New-Object System.Diagnostics.Process
\$process.StartInfo = \$start
if (-not \$process.Start()) { throw "failed to start \$target" }
\$stdoutTask = \$process.StandardOutput.ReadToEndAsync()
\$stderrTask = \$process.StandardError.ReadToEndAsync()
\$timedOut = -not \$process.WaitForExit(\$timeoutSeconds * 1000)
if (\$timedOut) {
    try { \$process.Kill() } catch {}
    [void]\$process.WaitForExit(2000)
} else {
    \$process.WaitForExit()
}
if (\$process.HasExited) {
    \$stdout = \$stdoutTask.GetAwaiter().GetResult()
    \$stderr = \$stderrTask.GetAwaiter().GetResult()
} else {
    # A failed Kill must not turn the harness itself into an unbounded wait on
    # the redirected pipe readers.  The process marker below remains -1.
    \$stdout = ''
    \$stderr = 'probe did not terminate within the bounded kill grace period'
}
if (\$stdout) { [Console]::Out.Write(\$stdout) }
if (\$stderr) {
    Write-Output 'AGXW_POSTBOOT_STDERR_BEGIN'
    [Console]::Out.Write(\$stderr)
    Write-Output 'AGXW_POSTBOOT_STDERR_END'
}
\$exitCode = if (\$process.HasExited) { [int]\$process.ExitCode } else { -1 }
Write-Output ("AGXW_POSTBOOT_PROCESS_TIMED_OUT={0}" -f [int][bool]\$timedOut)
Write-Output ("AGXW_POSTBOOT_PROCESS_EXIT={0}" -f \$exitCode)
POWERSHELL
)
    abg windows ps --slow "$probe_ps" | tee "$output"
}

# Capture the stable boot evidence before either execution probe can create a
# new GPU-VA update and replace the diagnostic record of the fixed zero anchor.
run_probe "$qdc_probe" '' "$out_dir/qdc.txt" 0
run_probe "$memory_probe" '--paging-diagnostics' "$out_dir/paging-before.txt" 0
run_probe "$d3d11_probe" '--system-hardware' "$out_dir/d3d11-system.txt" 1
run_probe "$vulkan_probe" '' "$out_dir/vulkan-system.txt" 0

# A second diagnostic read makes failures introduced by the compute/raster
# probes visible and proves direct-scanout counters never regressed.
run_probe "$memory_probe" '--paging-diagnostics' "$out_dir/paging-after.txt" 0

summary=$out_dir/summary.json
set +e
python3 "$parser" \
    --state "$out_dir/state.txt" \
    --qdc "$out_dir/qdc.txt" \
    --paging "$out_dir/paging-before.txt" \
    --post-paging "$out_dir/paging-after.txt" \
    --d3d11 "$out_dir/d3d11-system.txt" \
    --vulkan "$out_dir/vulkan-system.txt" \
    --expected-version "$expected_version" \
    --d3d11-backend "$d3d11_backend" >"$summary"
parse_status=$?
set -e
cat "$summary"
(( parse_status == 0 )) || die "validation failed; evidence retained at $out_dir"

print "AGXW_POSTBOOT_235_PASS evidence=$out_dir"
