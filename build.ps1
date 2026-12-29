# Builds ahk-mcp (x64 & x86):
#   bin\ahk-mcp.exe            (x64 MCP supervisor & multi-oracle router)
#   bin\ahk-mcp-launch-x64.exe (x64 launcher/attacher)
#   bin\ahk-mcp-launch-x86.exe (x86 launcher/attacher)
#   bin\ahk-mcp-agent-x64.dll  (x64 in-process debugger/tracer/shield)
#   bin\ahk-mcp-agent-x86.dll  (x86 in-process debugger/tracer/shield)

param(
    [string]$Vcvars64 = '',
    [string]$Vcvars32 = '',
    [switch]$WithMonitor
)

$ErrorActionPreference = 'Stop'

function Find-VsRoot {
    $vswhere = 'C:\Program Files (x86)\Microsoft Visual Studio\Installer\vswhere.exe'
    if (Test-Path $vswhere) {
        $r = & $vswhere -latest -products * -requires Microsoft.VisualStudio.Component.VC.Tools.x86.x64 -property installationPath
        if ($r) { return $r }
    }
    foreach ($p in @(
        'C:\Program Files\Microsoft Visual Studio\18\Community',
        'C:\Program Files\Microsoft Visual Studio\2022\Community',
        'C:\Program Files\Microsoft Visual Studio\2022\Professional',
        'C:\Program Files\Microsoft Visual Studio\2022\Enterprise'
    )) {
        if (Test-Path $p) { return $p }
    }
    throw 'Visual Studio installation not found.'
}

$vsRoot = Find-VsRoot
if (-not $Vcvars64) { $Vcvars64 = Join-Path $vsRoot 'VC\Auxiliary\Build\vcvars64.bat' }
if (-not $Vcvars32) { $Vcvars32 = Join-Path $vsRoot 'VC\Auxiliary\Build\vcvars32.bat' }

if (-not (Test-Path $Vcvars64)) { throw "vcvars64.bat not found: $Vcvars64" }
if (-not (Test-Path $Vcvars32)) { throw "vcvars32.bat not found: $Vcvars32" }

Write-Host "x64 toolset: $Vcvars64"
Write-Host "x86 toolset: $Vcvars32"

$root = Split-Path -Parent $MyInvocation.MyCommand.Path
$obj64 = Join-Path $root 'bin\obj64'
$obj86 = Join-Path $root 'bin\obj86'
New-Item -ItemType Directory -Force -Path (Join-Path $root 'bin'), $obj64, $obj86 | Out-Null

# Managed Keysharp bridge (AnyCPU; one build serves both agent architectures).
# Built before PATH is shortened for vcvars, since dotnet needs the full PATH.
$bridgeProj = Join-Path $root 'src\agent\keysharp-bridge\keysharp-bridge.csproj'
$bridgeOut = Join-Path $root 'bin\bridge-out'
dotnet publish $bridgeProj -c Release --nologo -o $bridgeOut | Out-Null
if ($LASTEXITCODE -ne 0) { throw "Keysharp bridge build failed with $LASTEXITCODE" }
Copy-Item (Join-Path $bridgeOut 'ahk-mcp-keysharp-bridge.dll') (Join-Path $root 'bin\ahk-mcp-keysharp-bridge.dll') -Force
# Bridge dependencies (Lib.Harmony) must sit beside the bridge DLL for the ALC resolver.
Get-ChildItem $bridgeOut -Filter '*.dll' | Where-Object { $_.Name -ne 'ahk-mcp-keysharp-bridge.dll' } | ForEach-Object {
    Copy-Item $_.FullName (Join-Path $root ('bin\' + $_.Name)) -Force
}

# Keep PATH short so vcvars*.bat never overflows cmd.exe's 8191-char limit, and restore in finally.
$origPath = $env:PATH
$env:PATH = "$env:SystemRoot\System32;$env:SystemRoot"

$commonSrc = @(
    'src\common\json.cpp',
    'src\common\encoding.cpp',
    'src\common\error_parse.cpp',
    'src\common\pe_info.cpp',
    'src\common\desktop.cpp',
    'src\common\ipc.cpp'
) -join ' '

$hubSrc = @(
    'src\hub\main.cpp',
    'src\hub\router.cpp',
    'src\hub\dbgp_server.cpp',
    'src\hub\session.cpp',
    'src\hub\trace_export.cpp',
    'src\hub\dap_server.cpp',
    'src\hub\web_ui.cpp',
    'src\hub\ghydra_client.cpp',
    'src\hub\rust_ahk_client.cpp',
    'src\hub\upstream.cpp',
    'src\hub\tool_index.cpp',
    'src\hub\artifact_store.cpp',
    'src\hub\dag.cpp',
    'src\hub\tools.cpp',
    'src\hub\tools_schema.cpp',
    'src\hub\tools_exec.cpp',
    'src\hub\tools_debug.cpp',
    'src\hub\tools_ghydra.cpp',
    'src\hub\tools_context.cpp',
    'src\hub\uia_inspector.cpp',
    'src\hub\tools_uia.cpp',
    'src\hub\lsp_client.cpp',
    'src\hub\tools_navigate.cpp',
    'src\hub\protocol_ext.cpp',
    'src\hub\docs_index.cpp',
    'src\hub\library_catalog.cpp',
    'src\hub\tools_docs.cpp',
    'src\hub\tools_library.cpp',
    'src\hub\tools_ops.cpp',
    'src\hub\path_policy.cpp',
    'src\hub\tools_files.cpp',
    'src\hub\tools_watch.cpp',
    'src\hub\http_mcp.cpp'
) -join ' '

$agentSrc = @(
    'src\agent\dllmain.cpp',
    'src\agent\iat_shield.cpp',
    'src\agent\key_tracker.cpp',
    'src\agent\trampoline.cpp',
    'src\agent\discovery.cpp',
    'src\agent\tracer.cpp',
    'src\agent\inspector.cpp',
    'src\agent\eval_bridge.cpp',
    'src\agent\keysharp.cpp',
    'src\agent\autoit.cpp',
    'src\agent\autoitx.cpp',
    'src\agent\veh_guard.cpp'
) -join ' '

$cflags = '/nologo /O2 /MT /MP /EHsc /std:c++17 /W4 /WX /DUNICODE /D_UNICODE /DWIN32_LEAN_AND_MEAN /DNOMINMAX'

$vcvarsLog64 = Join-Path $env:TEMP ("vcvars64-" + [guid]::NewGuid().ToString('N') + '.log')
$bat64 = Join-Path $env:TEMP ("build-ahk64-" + [guid]::NewGuid().ToString('N') + '.cmd')
@(
    '@echo off',
    "call `"$Vcvars64`" >`"$vcvarsLog64`" 2>&1",
    "if errorlevel 1 (type `"$vcvarsLog64`" & exit /b 1)",
    "cd /d `"$root`"",
    "cl $cflags /Fo:bin\obj64\ /Fe:bin\ahk-mcp.exe $commonSrc $hubSrc /link user32.lib advapi32.lib version.lib bcrypt.lib ws2_32.lib winhttp.lib shell32.lib ole32.lib oleaut32.lib dwmapi.lib gdi32.lib",
    'if errorlevel 1 exit /b 1',
    "cl $cflags /Fo:bin\obj64\ /Fe:bin\ahk-mcp-launch-x64.exe $commonSrc src\launcher\launcher.cpp /link user32.lib advapi32.lib version.lib bcrypt.lib",
    'if errorlevel 1 exit /b 1',
    "cl $cflags /LD /Fo:bin\obj64\ /Fe:bin\ahk-mcp-agent-x64.dll $commonSrc $agentSrc /link user32.lib advapi32.lib version.lib bcrypt.lib oleaut32.lib",
    'if errorlevel 1 exit /b 1'
) | Set-Content $bat64 -Encoding ascii

$vcvarsLog86 = Join-Path $env:TEMP ("vcvars86-" + [guid]::NewGuid().ToString('N') + '.log')
$bat86 = Join-Path $env:TEMP ("build-ahk86-" + [guid]::NewGuid().ToString('N') + '.cmd')
@(
    '@echo off',
    "call `"$Vcvars32`" >`"$vcvarsLog86`" 2>&1",
    "if errorlevel 1 (type `"$vcvarsLog86`" & exit /b 1)",
    "cd /d `"$root`"",
    "cl $cflags /Fo:bin\obj86\ /Fe:bin\ahk-mcp-launch-x86.exe $commonSrc src\launcher\launcher.cpp /link user32.lib advapi32.lib version.lib bcrypt.lib",
    'if errorlevel 1 exit /b 1',
    "cl $cflags /LD /Fo:bin\obj86\ /Fe:bin\ahk-mcp-agent-x86.dll $commonSrc $agentSrc /link user32.lib advapi32.lib version.lib bcrypt.lib oleaut32.lib",
    'if errorlevel 1 exit /b 1'
) | Set-Content $bat86 -Encoding ascii

$binDir = Join-Path $root 'bin'
Remove-Item (Join-Path $binDir 'ahk-mcp-hub.exe') -Force -ErrorAction SilentlyContinue
$outputTargets = @(
    'ahk-mcp.exe',
    'ahk-mcp-launch-x64.exe',
    'ahk-mcp-launch-x86.exe',
    'ahk-mcp-agent-x64.dll',
    'ahk-mcp-agent-x86.dll'
)
foreach ($outName in $outputTargets) {
    Get-ChildItem $binDir -Filter "$outName.old-*" -File -ErrorAction SilentlyContinue | ForEach-Object {
        Remove-Item $_.FullName -Force -ErrorAction SilentlyContinue
    }
    $targetBin = Join-Path $binDir $outName
    if (Test-Path $targetBin) {
        $isLocked = $false
        try {
            $fs = [System.IO.File]::Open($targetBin, 'Open', 'ReadWrite', 'None')
            $fs.Close()
            $fs.Dispose()
        } catch {
            $isLocked = $true
        }
        if ($isLocked) {
            $staleName = "$outName.old-" + [guid]::NewGuid().ToString('N').Substring(0, 8)
            Move-Item -Force $targetBin (Join-Path $binDir $staleName)
            Write-Host "Renamed locked $outName to $staleName"
        }
    }
}

Push-Location $root
try {
    cmd /c $bat64
    if ($LASTEXITCODE -ne 0) { throw "x64 build failed with $LASTEXITCODE" }
    cmd /c $bat86
    if ($LASTEXITCODE -ne 0) { throw "x86 build failed with $LASTEXITCODE" }
    if ($WithMonitor) {
        $env:PATH = $origPath
        $monBuild = Join-Path $root 'monitor\build.ps1'
        if (-not (Test-Path $monBuild)) { throw "monitor\build.ps1 not found: $monBuild" }
        & $monBuild
    }
} finally {
    $env:PATH = $origPath
    Pop-Location
    Remove-Item $bat64, $bat86, $vcvarsLog64, $vcvarsLog86 -ErrorAction SilentlyContinue
}

Get-ChildItem (Join-Path $root 'bin') -File | Where-Object { $_.Extension -in '.exe', '.dll' } | Select-Object Name, Length | Format-Table -AutoSize
