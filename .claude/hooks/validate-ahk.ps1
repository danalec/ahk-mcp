# PostToolUse hook: validate edited AutoHotkey files via ahk-mcp's check engines.
# Reads the Claude Code hook JSON from stdin; if tool_input.file_path is a .ahk
# file, runs `check` through bin\ahk-mcp.exe and reports load-time errors.
# Exit 0 = ok/warn, 2 = validation errors found (blocks in fail mode).
$ErrorActionPreference = 'Stop'
$raw = [Console]::In.ReadToEnd().TrimStart([char]0xFEFF).Trim()
try { $hook = $raw | ConvertFrom-Json } catch { exit 0 }
$file = $hook.tool_input.file_path
if (-not $file -or $file -notmatch '\.ahk$') { exit 0 }
if (-not (Test-Path $file)) { exit 0 }

$root = Split-Path -Parent (Split-Path -Parent $PSScriptRoot)
$hub = Join-Path $root 'bin\ahk-mcp.exe'
if (-not (Test-Path $hub)) { Write-Host "ahk-mcp.exe not found; skipping validation"; exit 0 }

$psi = New-Object System.Diagnostics.ProcessStartInfo
$psi.FileName = $hub
$psi.RedirectStandardInput = $true
$psi.RedirectStandardOutput = $true
$psi.RedirectStandardError = $true
$psi.UseShellExecute = $false
$psi.CreateNoWindow = $true
$cfg = [System.IO.Path]::GetTempFileName()
Set-Content -Path $cfg -Value '{}' -Encoding utf8
$psi.EnvironmentVariables['AHK_MCP_CONFIG'] = $cfg
$p = [System.Diagnostics.Process]::Start($psi)

function Send($obj) {
    $p.StandardInput.WriteLine(($obj | ConvertTo-Json -Depth 10 -Compress))
    $p.StandardInput.Flush()
}
Send @{ jsonrpc = '2.0'; id = 1; method = 'initialize'; params = @{ protocolVersion = '2025-06-18'; capabilities = @{}; clientInfo = @{ name = 'claude-hook'; version = '1' } } }
$null = $p.StandardOutput.ReadLine()
Send @{ jsonrpc = '2.0'; id = 2; method = 'tools/call'; params = @{ name = 'check'; arguments = @{ file = $file } } }
$resp = $p.StandardOutput.ReadLine()
$p.StandardInput.Close()
try { $p.WaitForExit(5000) | Out-Null } catch {}
if (-not $p.HasExited) { $p.Kill() }
Remove-Item $cfg -ErrorAction SilentlyContinue

try { $r = $resp | ConvertFrom-Json } catch { exit 0 }
$text = $r.result.content[0].text
try { $chk = $text | ConvertFrom-Json } catch { exit 0 }
if ($chk.ok -eq $false) {
    Write-Host "AHK validation failed for ${file}: $($chk.error) (line $($chk.line))"
    exit 2
}
Write-Host "AHK validation ok: $file"
exit 0
