<#
.SYNOPSIS
    Launch or attach to the AHK-MCP Live Inspector & Co-Debugger browser UI.
.DESCRIPTION
    Reuses any live ahk-mcp instance advertised in %LOCALAPPDATA%\ahk-mcp\live-hub.json
    (unless -ForceNew is specified), or starts bin\ahk-mcp.exe in standalone Co-Debug
    mode (--co-debug --standalone) and opens the default browser with the chosen theme.
.EXAMPLE
    .\scripts\launch-inspector.ps1
    .\scripts\launch-inspector.ps1 -Theme synthwave -Detached
    .\scripts\launch-inspector.ps1 -Port 7340 -DapPort 4720 -ForceNew
#>
[CmdletBinding()]
param(
    [int]$Port = 7331,
    [int]$DapPort = 4711,
    [string]$Theme = "",
    [switch]$NoBrowser,
    [switch]$ForceNew,
    [switch]$Detached
)

$ErrorActionPreference = "Stop"

$RepoRoot = Split-Path -Parent $PSScriptRoot
$HubExeCandidates = @(
    (Join-Path $RepoRoot "bin\ahk-mcp.exe"),
    (Join-Path $RepoRoot "ahk-mcp.exe")
)
$HubExe = $HubExeCandidates | Where-Object { Test-Path $_ } | Select-Object -First 1
if (-not $HubExe) { $HubExe = $HubExeCandidates[0] }
$LocalBase = if ($env:LOCALAPPDATA) { $env:LOCALAPPDATA } else { [System.IO.Path]::GetTempPath() }
$LiveHubFile = Join-Path (Join-Path $LocalBase "ahk-mcp") "live-hub.json"

if (-not $Theme) {
    $monStateBase = if ($env:LOCALAPPDATA) { $env:LOCALAPPDATA } elseif ($env:APPDATA) { $env:APPDATA } else { "" }
    $monStateFile = if ($monStateBase) { Join-Path (Join-Path $monStateBase "ahk-mcp-monitor") "state.json" } else { "" }
    if ($monStateFile -and (Test-Path -LiteralPath $monStateFile)) {
        try {
            $monDoc = Get-Content -Raw -LiteralPath $monStateFile | ConvertFrom-Json
            if ($monDoc.theme) { $Theme = ([string]$monDoc.theme).Trim().ToLowerInvariant() }
        } catch { }
    }
    if (-not $Theme) { $Theme = "eva" }
}

function Test-LoopbackPort([int]$TargetPort) {
    if ($TargetPort -le 0 -or $TargetPort -gt 65535) { return $false }
    $client = New-Object System.Net.Sockets.TcpClient
    try {
        $iar = $client.BeginConnect("127.0.0.1", $TargetPort, $null, $null)
        if (-not $iar.AsyncWaitHandle.WaitOne(250, $false)) { return $false }
        $client.EndConnect($iar)
        return $true
    } catch {
        return $false
    } finally {
        $client.Dispose()
    }
}

function Format-UiUrl([string]$BaseUrl, [string]$ThemeSlug) {
    $clean = $BaseUrl.TrimEnd("/")
    if ($ThemeSlug) {
        return "$clean/?theme=$($ThemeSlug.ToLowerInvariant())"
    }
    return "$clean/"
}

if (-not $ForceNew -and (Test-Path $LiveHubFile)) {
    try {
        $hub = Get-Content -Raw -Path $LiveHubFile | ConvertFrom-Json
        if ($hub.uiRunning -and ([int]$hub.uiPort -gt 0) -and (Test-LoopbackPort ([int]$hub.uiPort))) {
            $baseUrl = if ($hub.uiUrl) { [string]$hub.uiUrl } else { "http://127.0.0.1:$([int]$hub.uiPort)" }
            $targetUrl = Format-UiUrl $baseUrl $Theme
            Write-Host "[ahk-mcp-ui] Reusing active Live Inspector at $targetUrl (PID $($hub.pid), DAP :$($hub.dapPort))"
            if (-not $NoBrowser) {
                Start-Process $targetUrl
            }
            exit 0
        }
    } catch {
        # Stale or unreadable live-hub.json; fall through and launch fresh standalone hub.
    }
}

if (-not (Test-Path $HubExe)) {
    Write-Error "ahk-mcp.exe not found at '$HubExe'. Run .\build.ps1 first."
    exit 1
}

$cliArgs = @(
    "--co-debug",
    "--standalone",
    "--ui", "127.0.0.1:$Port",
    "--dap-tcp", "127.0.0.1:$DapPort"
)
if (-not $NoBrowser) {
    $cliArgs += "--open"
}
if ($Theme) {
    $cliArgs += @("--theme", $Theme)
}

$previewUrl = Format-UiUrl "http://127.0.0.1:$Port" $Theme
if ($Detached) {
    $proc = Start-Process -FilePath $HubExe -ArgumentList $cliArgs -WindowStyle Hidden -PassThru
    Write-Host "[ahk-mcp-ui] Launched detached Live Inspector (PID $($proc.Id)) -> $previewUrl"
    exit 0
}

Write-Host "[ahk-mcp-ui] Starting Live Inspector at $previewUrl (press Ctrl+C to stop)..."
& $HubExe @cliArgs
exit $LASTEXITCODE
