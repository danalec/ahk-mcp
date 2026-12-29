<#
.SYNOPSIS
    One-line Windows installer for ahk-mcp (hub, agents, launchers & ahk-mcp-monitor).
.EXAMPLE
    irm https://raw.githubusercontent.com/danalec/ahk-mcp/main/install.ps1 | iex
#>
param(
    [string]$Version = $(if ($env:AHK_MCP_VERSION) { $env:AHK_MCP_VERSION } else { "latest" }),
    [string]$InstallDir = $(if ($env:AHK_MCP_INSTALL_DIR) { $env:AHK_MCP_INSTALL_DIR } else { Join-Path $env:LOCALAPPDATA "ahk-mcp" }),
    [switch]$NoPath
)

$ErrorActionPreference = "Stop"
$Repo = "danalec/ahk-mcp"
[Net.ServicePointManager]::SecurityProtocol = [Net.SecurityProtocolType]::Tls12

function Resolve-ReleaseTag([string]$Req) {
    if ($Req -and $Req -ne "latest") {
        if ($Req.StartsWith("v")) { return $Req }
        return "v$Req"
    }
    $headers = @{ "User-Agent" = "ahk-mcp-installer" }
    $rel = Invoke-RestMethod -Uri "https://api.github.com/repos/$Repo/releases/latest" -Headers $headers -UseBasicParsing
    if (-not $rel.tag_name) {
        throw "Could not resolve latest release tag from github.com/$Repo."
    }
    return [string]$rel.tag_name
}

$arch = if ([Environment]::Is64BitOperatingSystem) { "x86_64" } else { throw "ahk-mcp prebuilt archive requires 64-bit Windows (runs both x64 and x86 AHK scripts)." }
$tag = Resolve-ReleaseTag $Version
$asset = "ahk-mcp-$tag-$arch-windows.zip"
$baseUrl = "https://github.com/$Repo/releases/download/$tag"

$tmpDir = Join-Path ([System.IO.Path]::GetTempPath()) ("ahk-mcp-install-" + [Guid]::NewGuid().ToString("N").Substring(0, 8))
New-Item -ItemType Directory -Force -Path $tmpDir | Out-Null

try {
    $zipPath = Join-Path $tmpDir $asset
    $sumsPath = Join-Path $tmpDir "SHA256SUMS"

    Write-Host ">> Downloading ahk-mcp $tag ($asset)..."
    Invoke-WebRequest -Uri "$baseUrl/$asset" -OutFile $zipPath -UseBasicParsing
    Invoke-WebRequest -Uri "$baseUrl/SHA256SUMS" -OutFile $sumsPath -UseBasicParsing

    $expected = $null
    foreach ($line in (Get-Content -Path $sumsPath)) {
        if ($line -match ("^([0-9a-fA-F]{64})\s+\*?{0}$" -f [Regex]::Escape($asset))) {
            $expected = $Matches[1].ToLowerInvariant()
            break
        }
    }
    if (-not $expected) {
        throw "Missing SHA256SUMS entry for $asset."
    }
    $actual = (Get-FileHash -Algorithm SHA256 -LiteralPath $zipPath).Hash.ToLowerInvariant()
    if ($actual -ne $expected) {
        throw "SHA-256 verification failed for $asset (expected $expected, got $actual)."
    }
    Write-Host ">> Verified SHA-256 ($actual)"

    if (Test-Path -LiteralPath $InstallDir) {
        New-Item -ItemType Directory -Force -Path $InstallDir | Out-Null
    } else {
        New-Item -ItemType Directory -Force -Path $InstallDir | Out-Null
    }
    Expand-Archive -LiteralPath $zipPath -DestinationPath $InstallDir -Force

    if (-not $NoPath) {
        $userPath = [Environment]::GetEnvironmentVariable("Path", "User")
        $parts = @()
        if ($userPath) { $parts = $userPath -split ";" | Where-Object { $_ } }
        $normTarget = $InstallDir.TrimEnd("\").ToLowerInvariant()
        $already = $parts | Where-Object { $_.TrimEnd("\").ToLowerInvariant() -eq $normTarget }
        if (-not $already) {
            $newPath = if ($parts.Count -gt 0) { ($parts + $InstallDir) -join ";" } else { $InstallDir }
            [Environment]::SetEnvironmentVariable("Path", $newPath, "User")
            if ($env:PATH -notlike "*$InstallDir*") { $env:PATH = "$InstallDir;$env:PATH" }
            Write-Host ">> Added '$InstallDir' to User PATH."
        }
    }

    Write-Host ""
    Write-Host "ahk-mcp $tag installed to: $InstallDir"
    Write-Host "Next steps:"
    Write-Host "  1. Download or link AutoHotkey runtimes:"
    Write-Host "     & `"$InstallDir\fetch-oracles.ps1`" download all --pin-profiles --verify --smoke"
    Write-Host "  2. Launch the browser Live Inspector (Evangelion UI):"
    Write-Host "     & `"$InstallDir\ahk-mcp-ui.cmd`""
    Write-Host "  3. Or launch the floating VST Monitor:"
    Write-Host "     & `"$InstallDir\ahk-mcp-monitor.exe`""
} finally {
    Remove-Item -LiteralPath $tmpDir -Recurse -Force -ErrorAction SilentlyContinue
}
