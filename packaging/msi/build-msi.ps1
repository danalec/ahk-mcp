# build-msi.ps1 -- build the ahk-mcp per-machine x64 Windows Installer (.msi).
#
#   pwsh -File packaging/msi/build-msi.ps1 -Version 2.0.3 -Force
#   powershell.exe -NoProfile -ExecutionPolicy Bypass -File packaging\msi\build-msi.ps1 -Version 2.0.3

[cmdletbinding()]
param(
    [string]$Version = '2.0.3',
    [string]$BinDir = '',
    [string]$Out = '',
    [switch]$SkipValidate,
    [switch]$SkipToolInstall,
    [switch]$Force
)

$ErrorActionPreference = 'Stop'
$here = $PSScriptRoot
$root = (Resolve-Path (Join-Path $here '..\..')).Path
if (-not $BinDir) { $BinDir = Join-Path $root 'bin' }
if (-not $Out) { $Out = Join-Path $root ".dist\ahk-mcp-$Version-x86_64.msi" }

# Ensure per-user dotnet tools directory is on PATH.
$dotnetTools = Join-Path $env:USERPROFILE '.dotnet\tools'
if ((Test-Path -LiteralPath $dotnetTools) -and ($env:PATH -notlike "*$dotnetTools*")) {
    $env:PATH = "$dotnetTools;$env:PATH"
}

$msiVersion = (& (Join-Path $here 'msi-version.ps1') -Version $Version | Select-Object -Last 1)
if (-not $msiVersion -or $msiVersion -notmatch '^\d+\.\d+\.\d+$') {
    throw "the version mapping failed for $Version"
}
$productCode = (& (Join-Path $here 'msi-product-code.ps1') -Version $Version -Arch x86_64 | Select-Object -Last 1)
if (-not $productCode -or $productCode -notmatch '^\{?[0-9A-F-]{36}\}?$') {
    throw "the ProductCode could not be derived for $Version"
}
$upgradeCode = 'B4D7E2A9-6F1C-4A83-9E52-7C3A1D8F4B61'
Write-Host ">> release $Version (x64) -> ProductVersion $msiVersion, ProductCode $productCode"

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
wix extension add WixToolset.UI.wixext/7.0.1 2>$null | Out-Null

if ((Test-Path -LiteralPath $Out -PathType Leaf) -and -not $Force) {
    $digest = (Get-FileHash -Algorithm SHA256 -LiteralPath $Out).Hash.ToLower()
    throw ("an MSI for $Version already exists at $Out (sha256 $digest); bump version or pass -Force to overwrite.")
}

$reqBins = @(
    'ahk-mcp.exe',
    'ahk-mcp-agent-x64.dll',
    'ahk-mcp-agent-x86.dll',
    'ahk-mcp-keysharp-bridge.dll',
    'ahk-mcp-launch-x64.exe',
    'ahk-mcp-launch-x86.exe',
    'ahk-mcp-monitor.exe'
)
foreach ($b in $reqBins) {
    $p = Join-Path $BinDir $b
    if (-not (Test-Path -LiteralPath $p -PathType Leaf)) {
        throw "missing required binary in ${BinDir}: $b (run .\build.ps1 -WithMonitor first)"
    }
}

$reqDocs = @('README.md', 'LICENSE', 'NOTICE', 'oracles.example.json', 'fetch-oracles.ps1', 'ahk-mcp-ui.cmd')
foreach ($d in $reqDocs) {
    $p = Join-Path $root $d
    if (-not (Test-Path -LiteralPath $p -PathType Leaf)) {
        throw "missing required root file: $p"
    }
}

$reqProfiles = @(
    'ahk-h-v1-x64.json', 'ahk-h-v1-x86.json',
    'ahk-h-v2-x64.json', 'ahk-h-v2-x86.json',
    'ahk-v1.1.37.02-x64.json', 'ahk-v1.1.37.02-x86.json',
    'ahk-v2.0.33-x64.json', 'ahk-v2.0.33-x86.json',
    'ahk-v2.1-alpha.39-x64.json', 'ahk-v2.1-alpha.39-x86.json',
    'ahk-v2.1-alpha.40-x64.json', 'ahk-v2.1-alpha.40-x86.json'
)
foreach ($prof in $reqProfiles) {
    $p = Join-Path $root "profiles\$prof"
    if (-not (Test-Path -LiteralPath $p -PathType Leaf)) {
        throw "missing required profile: $p"
    }
}

$reqTools = @('fetch_oracles.py', 'probe_profile.py')
foreach ($t in $reqTools) {
    $p = Join-Path $root "tools\$t"
    if (-not (Test-Path -LiteralPath $p -PathType Leaf)) {
        throw "missing required tool: $p"
    }
}

$reqScripts = @('launch-inspector.ps1')
foreach ($s in $reqScripts) {
    $p = Join-Path $root "scripts\$s"
    if (-not (Test-Path -LiteralPath $p -PathType Leaf)) {
        throw "missing required script: $p"
    }
}

$stage = Join-Path $root ".dist\stage-msi-$Version-x86_64"
if (Test-Path -LiteralPath $stage) { Remove-Item -LiteralPath $stage -Recurse -Force }
New-Item -ItemType Directory -Force -Path $stage, (Join-Path $stage 'profiles'), (Join-Path $stage 'tools'), (Join-Path $stage 'scripts') | Out-Null

try {
    foreach ($b in $reqBins) {
        Copy-Item -LiteralPath (Join-Path $BinDir $b) -Destination (Join-Path $stage $b) -Force
    }
    foreach ($d in $reqDocs) {
        Copy-Item -LiteralPath (Join-Path $root $d) -Destination (Join-Path $stage $d) -Force
    }
    foreach ($prof in $reqProfiles) {
        Copy-Item -LiteralPath (Join-Path $root "profiles\$prof") -Destination (Join-Path $stage "profiles\$prof") -Force
    }
    foreach ($t in $reqTools) {
        Copy-Item -LiteralPath (Join-Path $root "tools\$t") -Destination (Join-Path $stage "tools\$t") -Force
    }
    foreach ($s in $reqScripts) {
        Copy-Item -LiteralPath (Join-Path $root "scripts\$s") -Destination (Join-Path $stage "scripts\$s") -Force
    }

    New-Item -ItemType Directory -Force -Path (Split-Path $Out -Parent) | Out-Null
    $wxs = Join-Path $here 'Product.wxs'
    Write-Host '>> wix build (x64 MSI)'
    wix build $wxs `
        -arch x64 `
        -d "MsiVersion=$msiVersion" `
        -d "Version=$Version" `
        -d "ProductCode=$productCode" `
        -d "UpgradeCode=$upgradeCode" `
        -d "Stage=$stage" `
        -d "LicenseRtf=$(Join-Path $here 'license.rtf')" `
        -d "Resources=$(Join-Path $root 'resources')" `
        -ext WixToolset.UI.wixext/7.0.1 `
        -out $Out
    if ($LASTEXITCODE -ne 0) { throw "wix build failed ($LASTEXITCODE)" }

    if (-not (Test-Path -LiteralPath $Out -PathType Leaf)) {
        throw "wix build produced no MSI at $Out"
    }

    if (-not $SkipValidate) {
        Write-Host '>> wix msi validate'
        wix msi validate $Out
        if ($LASTEXITCODE -ne 0) { throw "the MSI failed validation ($LASTEXITCODE)" }
    }

    $expectedPc = "{$($productCode.Trim('{', '}').ToUpperInvariant())}"
    $expectedUc = "{$($upgradeCode.Trim('{', '}').ToUpperInvariant())}"
    $embedded = @{}
    $wi = $null; $db = $null; $view = $null; $rec = $null
    try {
        $wi = New-Object -ComObject WindowsInstaller.Installer
        $db = $wi.OpenDatabase((Resolve-Path -LiteralPath $Out).Path, 0)
        $view = $db.OpenView('SELECT Property, Value FROM Property')
        $null = $view.Execute()
        while ($true) {
            $rec = $view.Fetch()
            if (-not $rec) { break }
            $k = [string]$rec.StringData(1)
            if ($k -eq 'ProductCode' -or $k -eq 'UpgradeCode') {
                $embedded[$k] = [string]$rec.StringData(2)
            }
            [void][System.Runtime.InteropServices.Marshal]::FinalReleaseComObject($rec)
            $rec = $null
        }
        $null = $view.Close()
    } finally {
        if ($rec) { [void][System.Runtime.InteropServices.Marshal]::FinalReleaseComObject($rec) }
        if ($view) { [void][System.Runtime.InteropServices.Marshal]::FinalReleaseComObject($view) }
        if ($db) { [void][System.Runtime.InteropServices.Marshal]::FinalReleaseComObject($db) }
        if ($wi) { [void][System.Runtime.InteropServices.Marshal]::FinalReleaseComObject($wi) }
        [GC]::Collect()
        [GC]::WaitForPendingFinalizers()
    }
    if ($embedded['ProductCode'] -ne $expectedPc) {
        throw "embedded ProductCode mismatch (expected $expectedPc, got $($embedded['ProductCode']))"
    }
    if ($embedded['UpgradeCode'] -ne $expectedUc) {
        throw "embedded UpgradeCode mismatch (expected $expectedUc, got $($embedded['UpgradeCode']))"
    }

    $item = Get-Item -LiteralPath $Out
    $sha = (Get-FileHash -Algorithm SHA256 -LiteralPath $Out).Hash.ToUpperInvariant()
    Write-Host ">> ahk-mcp $Version MSI ready: $Out ($($item.Length) bytes, sha256 $sha, ProductCode $expectedPc, UpgradeCode $expectedUc)"
} finally {
    if (Test-Path -LiteralPath $stage) {
        Remove-Item -LiteralPath $stage -Recurse -Force
    }
}
