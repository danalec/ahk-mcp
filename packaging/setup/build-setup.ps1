# build-setup.ps1 -- build the ahk-mcp Windows setup bundle (.exe) from its MSI.
#
#   pwsh -File packaging/setup/build-setup.ps1 -Version 2.0.3 -Force
#   powershell.exe -NoProfile -ExecutionPolicy Bypass -File packaging\setup\build-setup.ps1 -Version 2.0.3

[cmdletbinding()]
param(
    [string]$Version = '2.0.3',
    [string]$Msi = '',
    [string]$Out = '',
    [switch]$SkipToolInstall,
    [switch]$Force
)

$ErrorActionPreference = 'Stop'
$here = $PSScriptRoot
$root = (Resolve-Path (Join-Path $here '..\..')).Path

# Ensure per-user dotnet tools directory is on PATH.
$dotnetTools = Join-Path $env:USERPROFILE '.dotnet\tools'
if ((Test-Path -LiteralPath $dotnetTools) -and ($env:PATH -notlike "*$dotnetTools*")) {
    $env:PATH = "$dotnetTools;$env:PATH"
}

# --- 1. Validate version -----------------------------------------------------
$parts = $Version -split '\.'
if ($parts.Count -lt 3 -or $parts.Count -gt 4) {
    throw "the release version must have three or four numeric fields: $Version"
}
foreach ($part in $parts) {
    if ($part -notmatch '^\d+$' -or [int]$part -gt 65535) {
        throw "invalid numeric field '$part' in version: $Version"
    }
}

if (-not $Msi) { $Msi = Join-Path $root ".dist\ahk-mcp-$Version-x86_64.msi" }
if (-not $Out) { $Out = Join-Path $root ".dist\ahk-mcp-$Version-x86_64-setup.exe" }

$upgradeCode = 'D9E3A6C4-8B2F-4E71-A395-5F1C8B2D7E40'
Write-Host ">> setup bundle $Version (x64) -> UpgradeCode $upgradeCode"

# --- 2. WiX 7 toolchain ------------------------------------------------------
if (-not $SkipToolInstall) {
    $wix = Get-Command wix -ErrorAction SilentlyContinue
    if (-not $wix) {
        Write-Host '>> installing the WiX 7 dotnet tool'
        dotnet tool install --global wix --version 7.0.1
        if ($LASTEXITCODE -ne 0) { throw 'the WiX tool could not be installed' }
        $env:PATH = "$dotnetTools;$env:PATH"
    }
}

wix eula accept wix7 2>$null | Out-Null
wix extension add WixToolset.BootstrapperApplications.wixext/7.0.1 2>$null | Out-Null
wix extension add WixToolset.Util.wixext/7.0.1 2>$null | Out-Null

# --- 3. Inputs & output guard ------------------------------------------------
if ((Test-Path -LiteralPath $Out -PathType Leaf) -and -not $Force) {
    $digest = (Get-FileHash -Algorithm SHA256 -LiteralPath $Out).Hash.ToLower()
    throw "a setup bundle already exists at $Out (sha256 $digest); pass -Force to overwrite it."
}

$themeFile = Join-Path $here 'DarkTheme.xml'
$assetsDir = Join-Path $here 'assets'
$logoPng   = Join-Path $root 'resources\logo.png'
$iconFile  = Join-Path $root 'resources\ahk-mcp.ico'
$wxs       = Join-Path $here 'Bundle.wxs'

$requiredAssets = @(
    'btn-primary.png',
    'btn-primary-hover.png',
    'btn-primary-pressed.png',
    'btn-secondary.png',
    'btn-secondary-hover.png',
    'btn-secondary-pressed.png',
    'divider.png',
    'card-bg.png'
) | ForEach-Object { Join-Path $assetsDir $_ }

foreach ($req in (@($Msi, $themeFile, $logoPng, $iconFile, $wxs) + $requiredAssets)) {
    if (-not (Test-Path -LiteralPath $req -PathType Leaf)) {
        throw "required setup input is missing: $req"
    }
}

$msiFull = (Resolve-Path -LiteralPath $Msi).Path
$msiLeaf = Split-Path $msiFull -Leaf

# --- 4. wix build ------------------------------------------------------------
New-Item -ItemType Directory -Force -Path (Split-Path $Out -Parent) | Out-Null
Write-Host ">> wix build bundle (x64) wrapping $msiLeaf"
wix build $wxs `
    -arch x64 `
    -d "Version=$Version" `
    -d "UpgradeCode=$upgradeCode" `
    -d "MsiPath=$msiFull" `
    -d "MsiName=$msiLeaf" `
    -d "ThemeFile=$themeFile" `
    -d "AssetsDir=$assetsDir" `
    -d "LogoPng=$logoPng" `
    -d "IconFile=$iconFile" `
    -ext WixToolset.BootstrapperApplications.wixext/7.0.1 `
    -ext WixToolset.Util.wixext/7.0.1 `
    -out $Out
if ($LASTEXITCODE -ne 0) { throw "wix build failed ($LASTEXITCODE)" }

if (-not (Test-Path -LiteralPath $Out -PathType Leaf)) {
    throw "wix build produced no setup executable at $Out"
}
$item = Get-Item -LiteralPath $Out
$sha = (Get-FileHash -Algorithm SHA256 -LiteralPath $Out).Hash.ToLower()
Write-Host ">> built $Out ($($item.Length) bytes, sha256 $sha)"
