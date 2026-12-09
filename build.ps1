# Builds ahk-mcp-injector (x64 & x86):
#   bin\ahk-mcp-hub.exe          (x64 MCP supervisor & multi-oracle router)
#   bin\ahk-mcp-inject-x64.exe   (x64 launcher/attacher)
#   bin\ahk-mcp-inject-x86.exe   (x86 launcher/attacher)
#   bin\ahk-mcp-payload-x64.dll  (x64 in-process debugger/tracer/shield)
#   bin\ahk-mcp-payload-x86.dll  (x86 in-process debugger/tracer/shield)

param(
    [string]$Vcvars64 = '',
    [string]$Vcvars32 = ''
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

# Keep PATH short so vcvars*.bat never overflows cmd.exe's 8191-char limit.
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
    'src\hub\ghydra_client.cpp',
    'src\hub\rust_ahk_client.cpp',
    'src\hub\upstream.cpp',
    'src\hub\tools.cpp'
) -join ' '

$payloadSrc = @(
    'src\payload\dllmain.cpp',
    'src\payload\iat_shield.cpp',
    'src\payload\trampoline.cpp',
    'src\payload\discovery.cpp',
    'src\payload\tracer.cpp',
    'src\payload\inspector.cpp',
    'src\payload\eval_bridge.cpp',
    'src\payload\veh_guard.cpp'
) -join ' '

$cflags = '/nologo /O2 /MT /EHsc /std:c++17 /W3 /DUNICODE /D_UNICODE /DWIN32_LEAN_AND_MEAN /DNOMINMAX'

$bat64 = Join-Path $env:TEMP ("build-ahk64-" + [guid]::NewGuid().ToString('N') + '.cmd')
@(
    '@echo off',
    "call `"$Vcvars64`" >nul 2>&1",
    'if errorlevel 1 exit /b 1',
    "cd /d `"$root`"",
    "cl $cflags /Fo:bin\obj64\ /Fe:bin\ahk-mcp-hub.exe $commonSrc $hubSrc /link user32.lib advapi32.lib version.lib bcrypt.lib ws2_32.lib winhttp.lib",
    'if errorlevel 1 exit /b 1',
    "cl $cflags /Fo:bin\obj64\ /Fe:bin\ahk-mcp-inject-x64.exe $commonSrc src\injector\injector.cpp /link user32.lib advapi32.lib version.lib bcrypt.lib",
    'if errorlevel 1 exit /b 1',
    "cl $cflags /LD /Fo:bin\obj64\ /Fe:bin\ahk-mcp-payload-x64.dll $commonSrc $payloadSrc /link user32.lib advapi32.lib version.lib bcrypt.lib oleaut32.lib",
    'if errorlevel 1 exit /b 1'
) | Set-Content $bat64 -Encoding ascii

$bat86 = Join-Path $env:TEMP ("build-ahk86-" + [guid]::NewGuid().ToString('N') + '.cmd')
@(
    '@echo off',
    "call `"$Vcvars32`" >nul 2>&1",
    'if errorlevel 1 exit /b 1',
    "cd /d `"$root`"",
    "cl $cflags /Fo:bin\obj86\ /Fe:bin\ahk-mcp-inject-x86.exe $commonSrc src\injector\injector.cpp /link user32.lib advapi32.lib version.lib bcrypt.lib",
    'if errorlevel 1 exit /b 1',
    "cl $cflags /LD /Fo:bin\obj86\ /Fe:bin\ahk-mcp-payload-x86.dll $commonSrc $payloadSrc /link user32.lib advapi32.lib version.lib bcrypt.lib oleaut32.lib",
    'if errorlevel 1 exit /b 1'
) | Set-Content $bat86 -Encoding ascii

Push-Location $root
try {
    cmd /c $bat64
    if ($LASTEXITCODE -ne 0) { throw "x64 build failed with $LASTEXITCODE" }
    cmd /c $bat86
    if ($LASTEXITCODE -ne 0) { throw "x86 build failed with $LASTEXITCODE" }
} finally {
    Pop-Location
    Remove-Item $bat64, $bat86 -ErrorAction SilentlyContinue
}

Get-ChildItem (Join-Path $root 'bin') -File | Where-Object { $_.Extension -in '.exe', '.dll' } | Select-Object Name, Length | Format-Table -AutoSize
