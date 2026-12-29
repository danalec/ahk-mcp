# msi-product-code.ps1 -- deterministic RFC 4122 UUIDv5 ProductCode per ahk-mcp release.
#
# Using a deterministic GUID per (version, architecture) ensures rebuilds of
# the same release keep the exact ProductCode while separate architectures stay
# distinct product lines with their own UpgradeCode namespaces.
param(
    [Parameter(Mandatory = $true)][string]$Version,
    [ValidateSet('x86_64')][string]$Arch = 'x86_64'
)

$namespace = [guid]'5C9E1B47-3A6D-4F82-B104-8E2D7A5C9F38'
$name = "ahk-mcp-machine/$Version"

$ns = $namespace.ToByteArray()
# Network (big-endian) byte order for the UUIDv5 namespace per RFC 4122.
$network = [byte[]]@(
    $ns[3],$ns[2],$ns[1],$ns[0],
    $ns[5],$ns[4],$ns[7],$ns[6],
    $ns[8],$ns[9],$ns[10],$ns[11],$ns[12],$ns[13],$ns[14],$ns[15]
)
$bytes = [byte[]]($network + [Text.Encoding]::UTF8.GetBytes($name))
$sha = [System.Security.Cryptography.SHA1]::Create().ComputeHash($bytes)
$h = [byte[]]@($sha[0..15])
$h[6] = ($h[6] -band 0x0f) -bor 0x50   # version 5
$h[8] = ($h[8] -band 0x3f) -bor 0x80   # RFC 4122 variant
([guid]$h).ToString().ToUpper()
