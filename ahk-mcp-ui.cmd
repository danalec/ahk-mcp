@echo off
setlocal
powershell.exe -NoProfile -ExecutionPolicy Bypass -File "%~dp0scripts\launch-inspector.ps1" %*
exit /b %ERRORLEVEL%
