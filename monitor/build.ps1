# Builds the standalone VST-patchbay semaphore monitor:
#   ..\bin\ahk-mcp-monitor.exe

$ErrorActionPreference = 'Stop'

$root = Split-Path -Parent $MyInvocation.MyCommand.Path
$repoRoot = Split-Path -Parent $root
$manifest = Join-Path $root 'Cargo.toml'
$targetDir = Join-Path $root 'target-win'
$binDir = Join-Path $repoRoot 'bin'

New-Item -ItemType Directory -Force -Path $binDir | Out-Null

cargo build --release --manifest-path $manifest --target-dir $targetDir
if ($LASTEXITCODE -ne 0) { throw "cargo build failed with $LASTEXITCODE" }

$builtExe = Join-Path $targetDir 'release\ahk-mcp-monitor.exe'
$destExe = Join-Path $binDir 'ahk-mcp-monitor.exe'

Get-ChildItem $binDir -Filter 'ahk-mcp-monitor.exe.old-*' -File -ErrorAction SilentlyContinue | ForEach-Object {
    Remove-Item $_.FullName -Force -ErrorAction SilentlyContinue
}
if (Test-Path $destExe) {
    try {
        $fs = [System.IO.File]::Open($destExe, 'Open', 'ReadWrite', 'None')
        $fs.Close()
        $fs.Dispose()
    } catch {
        $stale = 'ahk-mcp-monitor.exe.old-' + [guid]::NewGuid().ToString('N').Substring(0, 8)
        Move-Item -Force $destExe (Join-Path $binDir $stale)
        Write-Host "Renamed locked ahk-mcp-monitor.exe to $stale"
    }
}

Copy-Item -Force $builtExe $destExe
Get-Item $destExe | Select-Object Name, Length | Format-Table -AutoSize
