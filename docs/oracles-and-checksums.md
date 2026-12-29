# AutoHotkey Oracles, Downloader & Verified Checksums

← [Back to README](../README.md) · See also [Tools Overview](../tools/README.md)

## Fetching & Organizing AutoHotkey Binaries

`ahk-mcp` never bundles or tracks AutoHotkey executables in Git. Use `fetch-oracles.ps1` / `tools/fetch_oracles.py` to download and organize upstream releases from GitHub into `oracles\<family>\` (gitignored, auto-discovered by `OracleRouter`, or overridden via `AHK_MCP_ORACLES_DIR`) — or point to custom local installations:

```powershell
# Download verified Tier-1 releases (v1, v2, v2.1, h-v1, h-v2) + smoke-test live execution:
.\fetch-oracles.ps1 download all --pin-profiles --verify --smoke

# Or fetch latest GitHub releases / specific families:
.\fetch-oracles.ps1 download v2 h-v2 --verify

# Suggest common Windows installer paths and detect existing local installations:
.\fetch-oracles.ps1 suggest

# Point a family or single oracle to a custom local folder/.exe:
.\fetch-oracles.ps1 use v2="C:\Program Files\AutoHotkey\v2" h-v2="D:\Tools\AutoHotkey_H"

# Guided interactive menu (choose GitHub download vs detected vs custom path per family):
.\fetch-oracles.ps1 interactive
```

Downloaded layout under `oracles\`:

- `oracles\v1\` (`AutoHotkeyU64.exe`, `AutoHotkeyU32.exe`)
- `oracles\v2\` (`AutoHotkey64.exe`, `AutoHotkey32.exe`)
- `oracles\v2.1\` (`AutoHotkey64.exe`, `AutoHotkey32.exe`)
- `oracles\h-v1\` (`x64w\AutoHotkey.exe`, `Win32w\AutoHotkey.exe`, `AutoHotkey.dll`, `lib\`)
- `oracles\h-v2\` (`x64w\AutoHotkey.exe`, `Win32w\AutoHotkey.exe`, `AutoHotkey.dll`, `lib\`)

## Verified Latest Binary Checksums

`OracleRouter::LoadProfiles` loads `profiles/*.json` and matches user-supplied `AutoHotkey*.exe` binaries by SHA-256 (`checksumMatched`, `isLatestChecksum`, `latestChecksums` returned by MCP tool `version`):

| Oracle | Latest Version | Bits | SHA-256 | Upstream Release |
|---|---|---|---|---|
| `v1` | `1.1.37.02` | `64` | `effdea83c6b7a1dc2ce9e9d40e91dfd59bed9fcbd580903423648b7ca97d9696` | https://github.com/AutoHotkey/AutoHotkey/releases/tag/v1.1.37.02 |
| `v1-x86` | `1.1.37.02` | `32` | `ba35b8b4346b79b8bb4f97360025cb6befaf501b03149a3b5fef8f07bdf265c7` | https://github.com/AutoHotkey/AutoHotkey/releases/tag/v1.1.37.02 |
| `v2` | `2.0.35` | `64` | `e4177faaf1e41bf75e1bb6ad16ad89707e8c540d980ea5b2e1c4f0121958bc06` | https://github.com/AutoHotkey/AutoHotkey/releases/tag/v2.0.35 |
| `v2-x86` | `2.0.35` | `32` | `4abb7bbc41b26d3a217483d089590cfa415cb61b7ebc35cc107221b3126eb790` | https://github.com/AutoHotkey/AutoHotkey/releases/tag/v2.0.35 |
| `v2.1` | `2.1-alpha.41` | `64` | `a5b1263d55fc0b69794812e8f4abb206648994379eb89c49f1db7739106823c6` | https://github.com/AutoHotkey/AutoHotkey/releases/tag/v2.1-alpha.41 |
| `v2.1-x86` | `2.1-alpha.41` | `32` | `451fd9f337a86a769c92561f777a06fd7f48f4a497b696ec229d7c032717f78a` | https://github.com/AutoHotkey/AutoHotkey/releases/tag/v2.1-alpha.41 |
| `h-v1` | `1.1.37.02-H` | `64` | `0041408abe8d4f48141c954d1ce9f64746907541329bee681197cf90c3db9edb` | https://github.com/HotKeyIt/ahkdll-v1-release |
| `h-v1-x86` | `1.1.37.02-H` | `32` | `9c3d655b5ce6a137ba2748c1ffb51bf0638c494b5d43b2c414fcc3c23b6e1127` | https://github.com/HotKeyIt/ahkdll-v1-release |
| `h-v2` | `2.0-H` | `64` | `0ae1e8d420ef24237bfe05a90003c55215587004d528b7e2fe88b3c1270f214b` | https://github.com/HotKeyIt/ahkdll-v2-release |
| `h-v2-x86` | `2.0-H` | `32` | `798263fb593108af050e7195215f08730676e0fb0eedc9cf832235fa8dbd7126` | https://github.com/HotKeyIt/ahkdll-v2-release |

## Tier-1 Profile Management (`tools/probe_profile.py`)

To regenerate or verify Tier-1 PE offset profiles in `profiles/` from local unmodified binaries:

```powershell
python tools\probe_profile.py
python tools\probe_profile.py --verify "C:\Program Files\AutoHotkey\v2\AutoHotkey64.exe"
python tools\probe_profile.py --set-hash v2=<64-hex-sha256>
python tools\probe_profile.py --binary custom-v2=C:\path\AutoHotkey64.exe --oracle v2 --dialect v2 --version 2.0.34 --latest
```

Included verified profiles in `profiles/`:

- `ahk-v1.1.37.02-x64.json`, `ahk-v1.1.37.02-x86.json`
- `ahk-v2.0.35-x64.json`, `ahk-v2.0.35-x86.json` (latest), plus `ahk-v2.0.33-x64.json`, `ahk-v2.0.33-x86.json`
- `ahk-v2.1-alpha.41-x64.json`, `ahk-v2.1-alpha.41-x86.json` (latest), plus `ahk-v2.1-alpha.40-x64.json`, `ahk-v2.1-alpha.40-x86.json`, `ahk-v2.1-alpha.39-x64.json`, `ahk-v2.1-alpha.39-x86.json`
- `ahk-h-v1-x64.json`, `ahk-h-v1-x86.json`, `ahk-h-v2-x64.json`, `ahk-h-v2-x86.json`

## Additional Backends (AutoIt v3, AutoItX, Keysharp)

These backends are never downloaded and have no Tier-1 profiles: `OracleRouter` discovers installed binaries automatically.

| Oracle(s) | Binary | Version | Discovery |
|---|---|---|---|
| `autoit`, `autoit-x86` | `AutoIt3_x64.exe`, `AutoIt3.exe` | `3.3.18.0` | `C:\Program Files (x86)\AutoIt3` (or the registry `InstallDir`) |
| `autoitx`, `autoitx-x86` | `AutoItX3_x64.dll`, `AutoItX3.dll` | `3.3.18.0` | `<AutoIt3>\AutoItX\` |
| `keysharp` | `Keysharp.exe` | sibling build | sibling checkout `Keysharp\bin\{Debug,Release}\net10.0-windows\` |

- **AutoIt v3** (`autoit`, `autoit-x86`) — full backend (`eval`, `call`, trace, interactive debugger, watchpoints, live attach). See [AutoIt & AutoItX Backend](./autoit-backend.md).
- **AutoItX** (`autoitx`, `autoitx-x86`) — the DLL automation library hosted in-process by the launcher: the `autoitx` tool calls curated `AU3_*` exports, and `eval` supports expressions plus a one-shot AutoIt3 fallback for variables and unsupported builtins.
- **Keysharp** — the C# (.NET) AutoHotkey v2 implementation. See [Keysharp Backend](./keysharp-backend.md).

```powershell
# debug_launch examples
{ "interpreter": "autoit" }        # AutoIt3_x64.exe, started
{ "interpreter": "autoit-x86" }    # AutoIt3.exe (32-bit), started
{ "interpreter": "autoitx" }       # AutoItX3_x64.dll, hosted automation bridge
{ "interpreter": "keysharp" }      # Keysharp.exe (.NET)
```

## License & Non-Redistribution

- **`ahk-mcp` is dual-licensed under GNU AGPL-3.0-only** ([LICENSE](../LICENSE), [NOTICE](../NOTICE)) for open-source use, or a **commercial license** for closed-source / proprietary / SaaS deployments (contact `danalec@gmail.com`). It contains **zero AutoHotkey source code or binaries**.
- **Vanilla AutoHotkey and AutoHotkey_H are licensed under GNU GPL v2** (`GPL-2.0-only`) and are **never redistributed** in this repository or its releases. Users obtain official interpreters directly from upstream; `ahk-mcp.exe` inspects and instruments user-supplied binaries at runtime and verifies their SHA-256 checksums against `profiles/*.json`.
