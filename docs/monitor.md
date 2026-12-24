# Floating VST-Patchbay MCP Monitor (`bin/ahk-mcp-monitor.exe`)

← [Back to README](../README.md) · Related: [Setup by OS](./setup-by-os.md) · [Interactive Debugger & Live Inspector](./interactive-debugger.md)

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

- **Themes & Chassis**: 14 built-in hardware themes (`[t]` / left-click next, `Shift+T` / right-click on Windows opens a 14-theme picker menu with checkmark, `Shift+T` / X11 right-click steps backward, tray **Theme** submenu, or `--theme`): `obsidian`, `amber`, `nord`, `oled`, `crt`, `synthwave`, `silver` (light brushed aluminum), `dracula`, `gruvbox`, `mocha`, `solarized`, `tr808`, `barbie`, and `eva` (Evangelion NERV/MAGI tactical CRT HUD). Brushed gradient aluminum + drop shadow, `[M]` or double-click header bar toggles Compact Mini-Rack (`560x48`), **live drag-to-resize on all 8 edges & corners** + bottom-right hardware grip (`50..220%`, double-click grip or `Ctrl+0` resets to `100%`), `Ctrl +/-/0` stepped zoom, `Alt+Wheel` opacity, `Ctrl+Alt+M` global show/hide + dynamic notification-area semaphore tray icon, `WM_MOUSELEAVE`/`LeaveNotify` cursor/hover reset, `WM_DPICHANGED` crisp rescale, and per-monitor position & size persistence (`state.json`).
- **Live Inspector & Co-Debug Bridge (`[UI]` / `[U]`)**: Clickable **`UI`** button in both the Full Patchbay header and Compact Mini-Rack (plus **`[U]`** keyboard shortcut). Automatically detects `%LOCALAPPDATA%\ahk-mcp\live-hub.json`, displays `[U] UI:<port> DAP:<port>` in the footer, lights up **`[UI]`** green when a session is active, and opens the browser Live Inspector inheriting the monitor's current theme (`?theme=<id>`). If no live `--ui` hub is running, clicking **`[UI]`** (or pressing **`U`**) auto-launches `ahk-mcp.exe --co-debug --standalone --open --theme <id>` in the background. Supports **live two-way theme sync** via `%LOCALAPPDATA%\ahk-mcp-monitor\state.json` (SSE `event: theme` + `POST /api/theme`): changing themes in either `ahk-mcp-monitor.exe` or the Live Inspector Web UI updates the other automatically. See [Interactive Debugger & Live Inspector](./interactive-debugger.md).
- **Diagnostics & Navigation**: `[R]` / `[F5]` re-probe with generation tagging (`--probe-lazy` includes slow `npx`/`uvx` servers), `[Enter]` or double-click server card pings it (or runs parity smoke on Host/Oracle nodes), `[S]` / `--smoke` live syntax-check parity runner (`x := 1 + 1`), `[F]` toggle `AHK`/`ALL`, `[A]` cycle auto-reprobe interval (`0|15|30|60s`), live config hot-reload & binary file watcher (`mcp_config.json`, `oracles.json`, binaries), per-server uptime & min/max RTT stats (`UP:ok/tot`, `MIN`, `MAX`, also exported in `--json`) with red chassis alert flash on `Ok -> Error` or SHA-256 mismatch, clickable scrollbar + `PgUp`/`PgDn`/`Home`/`End` + auto-scroll on `Up`/`Down`, `[Tab]` / `[TOOLS]` paginated tool viewer with live substring search filter (type ASCII to filter, `Backspace`, `Left`/`Right` pages, `Esc` clears/exits), `Ctrl+C` copy diagnostics, `Ctrl+S` (or tray) save `ahk-mcp-patchbay.bmp` snapshot, `[O]` open binary folder, `[P]` pin topmost, right-click card menu, Unix `curl` HTTPS & chunked transfer decoding, `[Esc]` quit.
