$ErrorActionPreference = 'Stop'
$script = Join-Path $PSScriptRoot 'tools\fetch_oracles.py'
python.exe -I -u $script @args
exit $LASTEXITCODE
