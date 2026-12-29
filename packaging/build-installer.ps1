# build-installer.ps1 -- Build both the per-machine MSI and dark-theme Burn setup.exe for ahk-mcp.
#
#   powershell.exe -NoProfile -ExecutionPolicy Bypass -File packaging\build-installer.ps1 -Version 2.0.4 -Force

[cmdletbinding()]
param(
    [string]$Version = '',
    [string]$BinDir = '',
    [switch]$RebuildAssets,
    [switch]$SkipValidate,
    [switch]$SkipToolInstall,
    [switch]$Force
)

$ErrorActionPreference = 'Stop'
$here = $PSScriptRoot
$root = (Resolve-Path (Join-Path $here '..')).Path
if (-not $Version) { $Version = (Get-Content -LiteralPath (Join-Path $root 'VERSION') -Raw).Trim() }

if ($RebuildAssets -or -not (Test-Path -LiteralPath (Join-Path $root 'resources\ahk-mcp.ico') -PathType Leaf)) {
    & (Join-Path $here 'build-assets.ps1')
    if ($LASTEXITCODE -ne 0) { throw "build-assets.ps1 failed ($LASTEXITCODE)" }
}

$msiOut = Join-Path $root ".dist\ahk-mcp-$Version-x86_64.msi"
$exeOut = Join-Path $root ".dist\ahk-mcp-$Version-x86_64-setup.exe"

$msiArgs = @{
    Version = $Version
    Out     = $msiOut
}
if ($BinDir) { $msiArgs.BinDir = $BinDir }
if ($SkipValidate) { $msiArgs.SkipValidate = $true }
if ($SkipToolInstall) { $msiArgs.SkipToolInstall = $true }
if ($Force) { $msiArgs.Force = $true }

& (Join-Path $here 'msi\build-msi.ps1') @msiArgs
if ($LASTEXITCODE -ne 0) { throw "build-msi.ps1 failed ($LASTEXITCODE)" }

$setupArgs = @{
    Version = $Version
    Msi     = $msiOut
    Out     = $exeOut
}
if ($SkipToolInstall) { $setupArgs.SkipToolInstall = $true }
if ($Force) { $setupArgs.Force = $true }

& (Join-Path $here 'setup\build-setup.ps1') @setupArgs
if ($LASTEXITCODE -ne 0) { throw "build-setup.ps1 failed ($LASTEXITCODE)" }

Write-Host ''
Write-Host '=== ahk-mcp Windows Installer Artifacts ==='
foreach ($artifact in @($msiOut, $exeOut)) {
    $fi = Get-Item -LiteralPath $artifact
    $sha = (Get-FileHash -Algorithm SHA256 -LiteralPath $artifact).Hash.ToLower()
    Write-Host ("  {0,-42} {1,10:N0} B  sha256:{2}" -f $fi.Name, $fi.Length, $sha)
}
