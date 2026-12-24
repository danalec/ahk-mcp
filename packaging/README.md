# ahk-mcp Windows Packaging (`msi` + Dark-Theme `setup.exe`)

Builds the canonical per-machine **Windows Installer** (`.msi`) and the **dark-theme WiX Burn setup bundle** (`-setup.exe`) in the same two-layer layout as sibling `rgy` and `rgx`.

## Layout

- `packaging/build-assets.ps1` + `packaging/pack_ico.py` — deterministically slices/renders all MSI & Burn UI assets from `resources/src/{icon-master.png, panel-master.png}`:
  - `resources/ahk-mcp.ico` (7 frames: `16`–`256` px) & `resources/logo.png` (`64×64`)
  - `resources/dialog.bmp` (`493×312`, 24-bit) & `resources/banner.bmp` (`493×58`, 24-bit)
  - `resources/{exclam,info,new,up}.ico` (`16`/`32` px)
  - `packaging/setup/assets/*.png` (`btn-primary*`, `btn-secondary*`, `card-bg`, `divider`)
- `packaging/msi/` — canonical per-machine WiX 7 `.msi` (`Product.wxs`, `build-msi.ps1`, `msi-version.ps1`, `msi-product-code.ps1`, `license.rtf`) installing:
  - `ahk-mcp.exe`, `ahk-mcp-agent-{x64,x86}.dll`, `ahk-mcp-launch-{x64,x86}.exe`, `ahk-mcp-monitor.exe`
  - `profiles/*.json`, `tools/{fetch_oracles.py,probe_profile.py}`
  - `README.md`, `LICENSE`, `NOTICE`, `oracles.example.json`, `fetch-oracles.ps1`, `ahk-mcp-ui.cmd`, `scripts/launch-inspector.ps1`
  - Machine `PATH` (`ADDTOPATH`) & Start Menu shortcuts for `AHK-MCP Monitor` and `AHK-MCP Live Inspector` (`CREATESHORTCUT`)
  - Upgrade state keys under `HKLM\Software\danalec\ahk-mcp`
- `packaging/setup/` — compact single-window dark Burn bootstrapper (`Bundle.wxs`, `DarkTheme.xml`, `build-setup.ps1`) embedding the `.msi` (`Visible="no"`), offering an `Options` dialog (install folder, PATH toggle, Start Menu shortcut toggle), live progress, and a **Launch** button for `ahk-mcp-monitor.exe`.

## Building

Requires `.NET` WiX `7.0.1` (`build-msi.ps1` / `build-setup.ps1` auto-install and cache the WiX extensions if missing) and compiled binaries in `bin/`:

```powershell
# Build both .dist\ahk-mcp-<version>-x86_64.msi and .dist\ahk-mcp-<version>-x86_64-setup.exe:
powershell.exe -NoProfile -ExecutionPolicy Bypass -File packaging\build-installer.ps1 -Version 2.0.3 -Force
```

## Silent Install Switches

```powershell
# Burn setup bundle (.exe)
.\.dist\ahk-mcp-2.0.3-x86_64-setup.exe /quiet AddToPathCheckbox=1 CreateShortcutCheckbox=1

# Standalone MSI
msiexec /i .\.dist\ahk-mcp-2.0.3-x86_64.msi /qn ADDTOPATH=1 CREATESHORTCUT=1
```

## WinGet Manifests

WinGet manifests (`1.28.0` schema) live in `.winget/` alongside `PRIVACY.md` (`PrivacyUrl`, WinGet Policy 1.5.1). After publishing a GitHub release, verify the MSI's SHA-256 and embedded `Property` table (`ProductCode`, `UpgradeCode`, `ARPDISPLAYVERSION`) and update `.winget/`:

```powershell
# From the published GitHub release (verifies against SHA256SUMS + runs winget validate):
powershell.exe -NoProfile -ExecutionPolicy Bypass -File packaging\msi\sync-winget.ps1 -Version 2.0.3 -FromRelease

# Or from a local MSI built by build-msi.ps1:
powershell.exe -NoProfile -ExecutionPolicy Bypass -File packaging\msi\sync-winget.ps1 -Version 2.0.3 -Msi .dist\ahk-mcp-2.0.3-x86_64.msi
```
