# SPDX-License-Identifier: MIT
# Run from the interactive desktop with fspresent.exe built by d3d11-selftest.sh.
# A new process per swap chain exercises the compositor's shared resource opens.
param(
    [string]$Probe = "$PSScriptRoot\fspresent.exe",
    [ValidateRange(1, 1000)][int]$Runs = 12,
    [string]$Log = ".\repeat-flip-$([DateTime]::UtcNow.ToString('yyyyMMdd-HHmmss')).log"
)
$ErrorActionPreference = 'Stop'
$exe = (Resolve-Path -LiteralPath $Probe).Path
"Probe $exe SHA256 $((Get-FileHash -LiteralPath $exe).Hash)" |
    Out-File -LiteralPath $Log -Encoding utf8 -NoClobber
foreach ($i in 1..$Runs) {
    # Borderless, native panel size, flip discard, 60 presents.
    $output = & $exe 1 0 0 60
    $rc = $LASTEXITCODE
    "Run $i of $Runs, exit $rc" | Out-File -LiteralPath $Log -Encoding utf8 -Append
    $output | Out-File -LiteralPath $Log -Encoding utf8 -Append
    # fspresent can complete via its blt fallback even after a failed flip.
    if ($rc -ne 0 -or
        !($output -match '^dpi_aware=1 ') -or
        !($output -match '^adapter\[0\] .* flags=0x0 ') -or
        !($output -match '^D3D11CreateDevice\(adapter0\) hr=0x00000000 ') -or
        !($output -match '^CreateSwapChainForHwnd FLIP_DISCARD hr=0x00000000 ') -or
        !($output -match '^presents_ok=60 of 60 ') -or
        ($output -match '^frame\[\d+\] Present end hr=(?!0x00000000)')) {
        throw "Native flip failed on launch $i. See $Log"
    }
}
$result = "PASS $Runs native flip launches"
$result | Out-File -LiteralPath $Log -Encoding utf8 -Append
$result
