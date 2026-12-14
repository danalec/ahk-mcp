# Floating VST-Patchbay MCP Monitor (`bin/ahk-mcp-monitor.exe`)

← [Back to README](../README.md) · Related: [Setup by OS](./setup-by-os.md)

A separate, zero-dependency Rust (`#![no_std]` core + Win32 GDI/layered window & runtime-`dlopen` X11 backend) floating GUI tool under `monitor/` that probes configured MCP servers in parallel (`mcp_config.json`, `oracles.json`) and draws their live input/output routing topology, 3-lamp traffic-light semaphores, SHA-256 binary-hash match & syntax-parity LEDs, RTT oscilloscope sparklines, and animated Bezier patch cables like a VST audio rack:

![AHK-MCP Patchbay Monitor (Full VST Rack)](./images/ahk-mcp-monitor.png)

![AHK-MCP Patchbay Monitor (Compact Mini-Rack)](./images/ahk-mcp-monitor-mini.png)

### Evangelion UI Theme (`--theme eva`)

![AHK-MCP Patchbay Monitor — Evangelion UI](./images/ahk-mcp-monitor-eva.png)

![AHK-MCP Patchbay Monitor — Evangelion UI Mini-Rack](./images/ahk-mcp-monitor-eva-mini.png)

## Build & CLI Usage

```powershell
# Windows (outputs bin\ahk-mcp-monitor.exe):
.\monitor\build.ps1

# Launch floating VST patchbay window (AHK ecosystem by default; [F] toggles ALL):
.\bin\ahk-mcp-monitor.exe
.\bin\ahk-mcp-monitor.exe --mini --theme nord
.\bin\ahk-mcp-monitor.exe --list-themes

# Headless CLI semaphore/hash/parity check, JSON report, or 24-bit BMP snapshot:
.\bin\ahk-mcp-monitor.exe --check --smoke
.\bin\ahk-mcp-monitor.exe --all --json --smoke
.\bin\ahk-mcp-monitor.exe --dump-bmp patchbay.bmp --dump-mini-bmp mini.bmp
```

### Linux, FreeBSD & macOS Build

```bash
# Build native Rust binary (outputs monitor/target/release/ahk-mcp-monitor):
cargo build --release --manifest-path monitor/Cargo.toml

# Linux / FreeBSD with X11 (runtime dlopen("libX11.so.6"), zero -lX11 link dependency):
./monitor/target/release/ahk-mcp-monitor --mini --theme nord

# Any Unix host without X11 (including macOS headless CLI / BMP snapshots):
./monitor/target/release/ahk-mcp-monitor --all --json --smoke
./monitor/target/release/ahk-mcp-monitor --dump-bmp patchbay.bmp
```

See [Setup by OS](./setup-by-os.md) for OS-specific prerequisites and remote Windows host / WSL2 wiring.

## Features & Controls

- **Themes & Chassis**: 14 built-in hardware themes (`[t]` / left-click next, `Shift+T` / right-click previous, or `--theme`): `obsidian`, `amber`, `nord`, `oled`, `crt`, `synthwave`, `silver` (light brushed aluminum), `dracula`, `gruvbox`, `mocha`, `solarized`, `tr808`, `barbie`, and `eva` (Evangelion NERV/MAGI tactical CRT HUD). Brushed gradient aluminum + drop shadow, `[M]` Compact Mini-Rack (`560x48`), `Ctrl +/-/0` zoom (`85..150%`), `Alt+Wheel` opacity, `Ctrl+Alt+M` global show/hide + dynamic notification-area semaphore tray icon, and per-monitor position persistence (`state.json`).
- **Diagnostics**: `[R]` / `[F5]` re-probe (`--probe-lazy` includes slow `npx`/`uvx` servers), `[S]` / `--smoke` live syntax-check parity runner (`x := 1 + 1`), `[F]` toggle `AHK`/`ALL`, `[A]` cycle auto-reprobe interval (`0|15|30|60s`), automatic file watcher (`mcp_config.json`, `oracles.json`, binaries), `[Tab]` / `[TOOLS]` paginated tool inspector, `Ctrl+C` copy diagnostics, `[O]` open binary folder, `[P]` pin topmost, right-click card menu, `[Esc]` quit.
