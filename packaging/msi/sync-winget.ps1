# sync-winget.ps1 -- verify MSI SHA-256 and Property table, then sync .winget/ manifests.
#
#   powershell.exe -NoProfile -ExecutionPolicy Bypass -File packaging\msi\sync-winget.ps1 -Version 2.0.3 -FromRelease
#   powershell.exe -NoProfile -ExecutionPolicy Bypass -File packaging\msi\sync-winget.ps1 -Version 2.0.3 -Msi .dist\ahk-mcp-2.0.3-x86_64.msi

[cmdletbinding()]
param(
    [Parameter(Mandatory = $true)][string]$Version,
    [string]$Msi = '',
    [switch]$FromRelease,
    [string]$ReleaseDate = '',
    [switch]$SkipValidate,
    [string]$Repo = 'danalec/ahk-mcp'
)

$ErrorActionPreference = 'Stop'
$here = $PSScriptRoot
$root = (Resolve-Path (Join-Path $here '..\..')).Path
$wingetDir = Join-Path $root '.winget'
$tag = "v$Version"
$msiName = "ahk-mcp-$Version-x86_64.msi"
$expectedUpgradeCode = '{B4D7E2A9-6F1C-4A83-9E52-7C3A1D8F4B61}'

function Normalize-Guid([string]$g) {
    $s = $g.Trim().Trim('{', '}').ToUpperInvariant()
    if ($s -notmatch '^[0-9A-F]{8}-[0-9A-F]{4}-[0-9A-F]{4}-[0-9A-F]{4}-[0-9A-F]{12}$') {
        throw "invalid GUID value: '$g'"
    }
    return "{$s}"
}

function Read-MsiProperties([string]$msiPath) {
    $props = @{}
    $wi = $null
    $db = $null
    $view = $null
    $rec = $null
    try {
        $wi = New-Object -ComObject WindowsInstaller.Installer
        $db = $wi.OpenDatabase($msiPath, 0)
        $view = $db.OpenView('SELECT Property, Value FROM Property')
        $null = $view.Execute()
        while ($true) {
            $rec = $view.Fetch()
            if (-not $rec) { break }
            $k = [string]$rec.StringData(1)
            $v = [string]$rec.StringData(2)
            $props[$k] = $v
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
    return ,$props
}

function Write-Utf8Lf([string]$path, [string]$content) {
    $lf = $content -replace "`r`n", "`n"
    $utf8NoBom = New-Object System.Text.UTF8Encoding($false)
    [System.IO.File]::WriteAllText($path, $lf, $utf8NoBom)
}

$expectedPcRaw = (& (Join-Path $here 'msi-product-code.ps1') -Version $Version -Arch x86_64 | Select-Object -Last 1)
$expectedProductCode = Normalize-Guid ([string]$expectedPcRaw)

$tmpDir = $null
try {
    $msiPath = $Msi
    if (-not $msiPath) {
        if (-not $FromRelease) {
            throw 'Provide either -Msi <path> or -FromRelease.'
        }
        $tmpDir = Join-Path ([System.IO.Path]::GetTempPath()) ("ahk-mcp-winget-" + [Guid]::NewGuid().ToString('N').Substring(0, 8))
        New-Item -ItemType Directory -Force -Path $tmpDir | Out-Null
        $msiPath = Join-Path $tmpDir $msiName
        $sumsPath = Join-Path $tmpDir 'SHA256SUMS'
        $baseUrl = "https://github.com/$Repo/releases/download/$tag"

        Write-Host ">> Downloading $msiName and SHA256SUMS from $tag"
        Invoke-WebRequest -UseBasicParsing -Uri "$baseUrl/$msiName" -OutFile $msiPath
        Invoke-WebRequest -UseBasicParsing -Uri "$baseUrl/SHA256SUMS" -OutFile $sumsPath

        $expectedSum = $null
        foreach ($line in (Get-Content -LiteralPath $sumsPath)) {
            if ($line -match ("^([0-9a-fA-F]{{64}})\s+\*?{0}$" -f [Regex]::Escape($msiName))) {
                $expectedSum = $Matches[1].ToUpperInvariant()
                break
            }
        }
        if (-not $expectedSum) {
            throw "SHA256SUMS does not contain an entry for $msiName."
        }
        $actualSum = (Get-FileHash -Algorithm SHA256 -LiteralPath $msiPath).Hash.ToUpperInvariant()
        if ($actualSum -ne $expectedSum) {
            throw "SHA-256 mismatch for $msiName (SHA256SUMS=$expectedSum, downloaded=$actualSum)."
        }
        Write-Host ">> SHA256SUMS match confirmed: $actualSum"
    }

    if (-not (Test-Path -LiteralPath $msiPath -PathType Leaf)) {
        throw "MSI file not found: $msiPath"
    }
    $msiPath = (Resolve-Path -LiteralPath $msiPath).Path
    $sha256 = (Get-FileHash -Algorithm SHA256 -LiteralPath $msiPath).Hash.ToUpperInvariant()

    $props = Read-MsiProperties $msiPath
    foreach ($req in @('ProductCode', 'UpgradeCode', 'ProductName', 'ARPDISPLAYVERSION')) {
        if (-not $props.ContainsKey($req) -or -not $props[$req]) {
            throw "MSI Property table is missing '$req'."
        }
    }
    $productCode = Normalize-Guid $props['ProductCode']
    $upgradeCode = Normalize-Guid $props['UpgradeCode']
    $displayVer = $props['ARPDISPLAYVERSION'].Trim()

    if ($productCode -ne $expectedProductCode) {
        throw "MSI ProductCode mismatch (expected $expectedProductCode, embedded $productCode)."
    }
    if ($upgradeCode -ne $expectedUpgradeCode) {
        throw "MSI UpgradeCode mismatch (expected $expectedUpgradeCode, embedded $upgradeCode)."
    }
    if ($displayVer -ne $Version) {
        throw "MSI ARPDISPLAYVERSION mismatch (expected $Version, embedded $displayVer)."
    }

    Write-Host ">> Verified MSI Property table: ProductName=$($props['ProductName']), ARPDISPLAYVERSION=$displayVer, ProductCode=$productCode, UpgradeCode=$upgradeCode"

    if (-not $ReleaseDate) {
        if ($FromRelease -and (Get-Command gh -ErrorAction SilentlyContinue)) {
            $pub = (& gh release view $tag --repo $Repo --json publishedAt --jq '.publishedAt' 2>$null | Select-Object -Last 1)
            if ($pub -and $pub -match '^(\d{4}-\d{2}-\d{2})') {
                $ReleaseDate = $Matches[1]
            }
        }
        if (-not $ReleaseDate) {
            $ReleaseDate = (Get-Date).ToUniversalTime().ToString('yyyy-MM-dd')
        }
    }

    $installerUrl = "https://github.com/$Repo/releases/download/$tag/$msiName"
    $versionFile = Join-Path $wingetDir 'danalec.ahk-mcp.yaml'
    $localeFile = Join-Path $wingetDir 'danalec.ahk-mcp.locale.en-US.yaml'
    $installerFile = Join-Path $wingetDir 'danalec.ahk-mcp.installer.yaml'

    $verText = [System.IO.File]::ReadAllText($versionFile)
    $verText = [Regex]::Replace($verText, '(?m)^PackageVersion: .*$', "PackageVersion: $Version")
    Write-Utf8Lf $versionFile $verText

    $locText = [System.IO.File]::ReadAllText($localeFile)
    $locText = [Regex]::Replace($locText, '(?m)^PackageVersion: .*$', "PackageVersion: $Version")
    $locText = [Regex]::Replace($locText, '(?m)^ReleaseNotesUrl: .*$', "ReleaseNotesUrl: https://github.com/$Repo/releases/tag/$tag")
    Write-Utf8Lf $localeFile $locText

    $insText = [System.IO.File]::ReadAllText($installerFile)
    $insText = [Regex]::Replace($insText, '(?m)^PackageVersion: .*$', "PackageVersion: $Version")
    $insText = [Regex]::Replace($insText, '(?m)^ReleaseDate: .*$', "ReleaseDate: $ReleaseDate")
    $insText = [Regex]::Replace($insText, '(?m)^(\s*InstallerUrl:\s*).*$', "`$1$installerUrl")
    $insText = [Regex]::Replace($insText, '(?m)^(\s*InstallerSha256:\s*).*$', "`$1$sha256")
    $insText = [Regex]::Replace($insText, '(?m)^(\s*ProductCode:\s*).*$', "`$1'$productCode'")
    $insText = [Regex]::Replace($insText, '(?m)^(\s*- UpgradeCode:\s*).*$', "`$1'$upgradeCode'")
    Write-Utf8Lf $installerFile $insText

    Write-Host ">> Updated .winget/ manifests: Version=$Version, ReleaseDate=$ReleaseDate, Sha256=$sha256, ProductCode=$productCode"

    if (-not $SkipValidate) {
        $winget = Get-Command winget -ErrorAction SilentlyContinue
        if (-not $winget) {
            $candidate = Join-Path $env:LOCALAPPDATA 'Microsoft\WindowsApps\winget.exe'
            if (Test-Path -LiteralPath $candidate -PathType Leaf) { $winget = $candidate }
        }
        if (-not $winget) {
            throw 'winget.exe not found; re-run with -SkipValidate if running outside a WinGet-capable host.'
        }
        Write-Host ">> winget validate --manifest $wingetDir"
        & $winget validate --manifest $wingetDir
        if ($LASTEXITCODE -ne 0) {
            throw "winget validate failed ($LASTEXITCODE)"
        }
    }
} finally {
    if ($tmpDir -and (Test-Path -LiteralPath $tmpDir)) {
        Remove-Item -LiteralPath $tmpDir -Recurse -Force
    }
}
