# Interactive Debugger, Live Inspector, Time-Travel & Multi-Client Co-Debugging

`ahk-mcp` pairs its in-process instrumentation engine (`eval_bridge`, `DR0–DR3` hardware watchpoints, `key_tracker`, `iat_shield`, `tracer`) with five interactive debugging interfaces that can run standalone or **simultaneously across MCP, DAP, and Web UI clients on the exact same session**.

## Quick Launchers & CLI Modes

### 1-Click Browser Launcher (`ahk-mcp-ui.cmd` / `launch-inspector.ps1`)

To open the **Live Inspector & Co-Debugger Web UI** directly in your default browser without an IDE or AI client:

```powershell
# Double-click ahk-mcp-ui.cmd in Explorer, or run from PowerShell:
.\ahk-mcp-ui.cmd
.\scripts\launch-inspector.ps1 -Theme eva -Port 7331 -DapPort 4711
.\scripts\launch-inspector.ps1 -Theme synthwave -Detached
```

How the launcher works:
1. If an active Co-Debug hub is already advertised in `%LOCALAPPDATA%\ahk-mcp\live-hub.json` (and its loopback port responds), it reuses that live session and opens the browser tab directly (`http://127.0.0.1:<port>/?theme=<id>`).
2. Otherwise it launches `bin\ahk-mcp.exe --co-debug --standalone --ui 127.0.0.1:<port> --dap-tcp 127.0.0.1:<dap> --open --theme <id>`.

### Monitor Visual Shortcut (`ahk-mcp-monitor.exe`)

In both **Full Patchbay** and **Compact Mini-Rack** modes of [`ahk-mcp-monitor.exe`](./monitor.md), click the header **`[UI]`** button (or press **`U`**):
- Lights up active when a live `--ui` / `--co-debug` session is running, opening the Live Inspector URL with the monitor's **currently selected theme** (`?theme=<id>`).
- If no hub is running yet, **`[UI]`** / **`[U]`** automatically spawns `ahk-mcp.exe --co-debug --standalone --open --theme <id>` in the background and opens your browser.

### `ahk-mcp.exe` Mode Flags

| Mode | Command | Transport / Purpose |
|---|---|---|
| MCP stdio (default) | `.\bin\ahk-mcp.exe` | Standard JSON-RPC 2.0 MCP server for Antigravity / Claude / Cursor |
| Co-Debug (MCP + UI + DAP) | `.\bin\ahk-mcp.exe --co-debug` | MCP stdio + HTTP Live Inspector (`:7331`) + DAP TCP (`:4711`) sharing sessions |
| Standalone Browser UI | `.\bin\ahk-mcp.exe --co-debug --standalone --open` | Keeps Web UI + DAP TCP alive without stdin (ideal for double-click / `--detach`) |
| Standalone DAP stdio | `.\bin\ahk-mcp.exe --dap` | Native Debug Adapter Protocol over stdin/stdout for IDEs & editors |
| Custom ports & theme | `.\bin\ahk-mcp.exe --ui 127.0.0.1:7331 --dap-tcp 127.0.0.1:4711 --theme eva` | Bind custom loopback ports and pre-select browser UI theme |

---

## 1. Native Debug Adapter Protocol (`--dap` & `--dap-tcp`)

`bin\ahk-mcp.exe` implements standard Debug Adapter Protocol (`Content-Length` framing) over stdio or loopback TCP:

```powershell
# Standalone stdio DAP (spawned by VS Code / Antigravity / Cursor / Neovim / Zed)
.\bin\ahk-mcp.exe --dap

# Dual mode: MCP stdio for AI agent + loopback TCP DAP + Live Inspector UI
.\bin\ahk-mcp.exe --co-debug
# Or custom ports:
.\bin\ahk-mcp.exe --dap-tcp 127.0.0.1:4711 --ui 127.0.0.1:7331
```

### Supported DAP Capabilities

- **Breakpoints**: Line breakpoints, compiled in-process conditions (`i == 5`), hit counts (`>= 10`, `== 5`, `% 4`), and non-pausing **Logpoints**.
- **Hardware Data Breakpoints (`DR0–DR3`)**: Right-click any variable in your editor -> *Break on Value Change* (`write` or `readWrite`) to pause execution cleanly when its memory changes (`pause_on_hit: true`).
- **Running-Mode Debug Console & REPL**: Evaluate AHK expressions (`hits.Length`, `obj.Prop`), call functions, or run interactive REPL commands **even while the script is running without pausing**:
  - `:keys` / `:hotkeys` / `:hooks [on|off|reclaim]`
  - `:inject <combo>` (e.g. `:inject ^+k`)
  - `:dialogs` / `:gui [show|hide]`
  - `:trace [N]` / `:profile` / `:export [path]`
  - `:sessions` / `:use <session_id>` (switch live Co-Debug sessions)
- **Suppressed Popups & Output**: Headless `MsgBox` / error dialogs appear in the Debug Console (`[AHK Dialog Suppressed] ...`) instead of stealing OS focus.

### Editor & DAP Client Configurations

Any DAP-compatible client can spawn `bin\ahk-mcp.exe --dap` over stdio, or connect over loopback TCP to `--dap-tcp 127.0.0.1:4711` (published in `%LOCALAPPDATA%\ahk-mcp\live-hub.json`) to join an active Co-Debug session (`sessionId` in `attach` arguments, or switched live via `:use <session_id>`).

#### Neovim (`nvim-dap`)

```lua
local dap = require("dap")
dap.adapters["ahk-mcp"] = {
  type = "executable",
  command = "C:/path/to/ahk-mcp/bin/ahk-mcp.exe",
  args = { "--dap" },
}
dap.configurations.autohotkey = {
  {
    type = "ahk-mcp",
    request = "launch",
    name = "Launch AHK (ahk-mcp)",
    program = "${file}",
    interpreter = "v2.1",
    suppressDialogs = true,
    trace = true,
  },
}
```

#### Zed (`debug.json`)

```json
[
  {
    "label": "AHK (ahk-mcp DAP)",
    "adapter": "ahk-mcp",
    "request": "launch",
    "program": "$ZED_FILE",
    "interpreter": "v2.1"
  }
]
```

---

## 2. Embedded Live Inspector Web UI (`--ui` & `debug_ui`)

![AHK-MCP Live Inspector — Evangelion UI](./images/live-inspector-eva.png)

Start the loopback-only HTTP/1.1 + SSE dashboard directly via [`ahk-mcp-ui.cmd`](../ahk-mcp-ui.cmd), CLI (`--ui 7331` / `--co-debug --standalone --open`), the **`[UI]`** button in `ahk-mcp-monitor.exe`, or dynamically from any MCP session via `debug_ui`:

```json
{ "tool": "debug_ui", "arguments": { "action": "start", "ui_port": 7331, "dap_port": 4711, "open_browser": true } }
```

### 14 Monitor-Synced Themes (Default: **Evangelion UI**)

Both the Live Inspector Web UI and standalone exported Time-Travel HTML files bundle all **14 hardware themes** ported from [`monitor/crates/core/src/theme.rs`](../monitor/crates/core/src/theme.rs), defaulting to **Evangelion UI (`eva`)** with its NERV/MAGI tactical hazard strip and angular HUD styling:

- **`eva`** *(default)* — Evangelion UI (`data-hud="1"`, orange/black hazard bar, `0px` tactical borders)
- Dark Rack & Retro: **`obsidian`**, **`amber`**, **`nord`**, **`oled`**, **`crt`**, **`synthwave`**, **`dracula`**, **`gruvbox`**, **`mocha`**, **`solarized`**, **`tr808`**, **`barbie`**
- Light Faceplate: **`silver`** (Eurorack Silver)

Switch anytime using the header **`Theme:`** dropdown (or keep both apps synchronized automatically):

- **Live Two-Way Sync with `ahk-mcp-monitor.exe`**: Both the Live Inspector server (`web_ui.cpp`), `trace_export` offline `.html` files, and `ahk-mcp-ui.cmd` read `%LOCALAPPDATA%\ahk-mcp-monitor\state.json` on load so the browser opens matching your monitor's active theme (`data-theme` / `window.__AHK_MONITOR_THEME__`) with zero paint flash. Changing themes in **`ahk-mcp-monitor.exe`** (`[T]` / theme picker) pushes an SSE **`event: theme`** update to open browser tabs in real time; changing themes in the Live Inspector **`Theme:`** dropdown calls authenticated **`POST /api/theme`** (`X-AHK-Token`) to update `state.json` (preserving placement, pin, zoom, and other monitor settings) and `ahk-mcp-monitor.exe` switches live to match.
- **Explicit Override / Offline Fallback**: Pass `?theme=<id>` in the URL (`http://127.0.0.1:7331/?theme=synthwave` or `file:///path/to/trace.html?theme=silver`) to override per-tab; offline exported `.html` files also remember selections in `localStorage` (`ahk-mcp-theme`).

Security defaults:
- Binds strictly to `127.0.0.1` and rejects non-loopback `Host` headers (`403 Forbidden`) to prevent DNS rebinding.
- Generates a random 32-hex `X-AHK-Token` required on all `POST /api/tool` and `POST /api/theme` requests (`401 Unauthorized` without token).

Panels in the zero-CDN offline SPA (`http://127.0.0.1:<port>/`):
1. **Co-Debug Control Bar**: Live session selector, `+ Launch`, 1-click **Attach PID** (`debug_processes`), `Continue` / `Pause` / `Step Over` / `Step Into` / `Step Out` / `Detach` / `Terminate`, and SSE live status indicator.
2. **Hotkey & Key Timeline**: Live stream of keyhooks, hotkeys, static/live conflicts, emergency **Disable Hooks / Enable Hooks / Reclaim Hooks**, and **Replay Key**.
3. **Headless Dialogs & Memory GUIs**: Intercepted `MsgBox`/error popups and memory-only `Gui` windows with **"Render Window Now"** (`gui_render show/hide`).
4. **Live Watch, Call Stack & Profiler Heatmap**: Auto-evaluating expressions without pausing (`eval` safepoint), stack frames, locals/globals, and microsecond hotspots.
5. **Time-Travel Scrubber**: Range slider across unified `exec`, `win32`, `key`, `dialog`, `snapshot`, and `crash` tracks with synchronized inline source highlighting, `-200ms` jump, snapshot capture, and `.html`/Speedscope export.
6. **Live REPL & `#HotIf` / `WinTitle` Scratchpad**: Test `eval`, `WinExist(...)`, and isolated key injection (`auto` | `hotkey` | `ll_hook`) live.

---

## 3. Time-Travel Timeline & Offline Export (`timeline_read`, `trace_export`)

Aggregate traces, Win32 API calls, `KeyHistory`, dialogs, crash telemetry, and state snapshots from any active or exited session:

- `timeline_read(session_id, last_ms=200, capture_snapshot=true)`: Returns unified chronological tracks plus referenced source lines.
- `trace_export(session_id, format="html" | "speedscope", output_path?)`:
  - **`html`**: Writes a 100% offline self-contained interactive Time-Travel Scrubber + Canvas Flamegraph + Source Heatmap file.
  - **`speedscope`**: Writes balanced `evented` microsecond JSON compatible with [speedscope.app](https://www.speedscope.app/).

---

## 4. Multi-Client Co-Debugging (MCP + DAP + Web UI) & Monitor Bridge

When `--co-debug` or `debug_ui(action="start", dap_port=4711)` is active, `ahk-mcp.exe` writes `%LOCALAPPDATA%\ahk-mcp\live-hub.json` (cleaned automatically on exit):

- **MCP Client (stdio)** + **Editor / IDE (TCP DAP)** + **Live Inspector (HTTP/SSE)** all operate on the exact same `session_id` (`dbg-1`, ...). Disconnecting a Co-Debug DAP client or closing a browser tab leaves the MCP session alive.
- **`ahk-mcp-monitor.exe`** detects `live-hub.json` automatically, shows `[U] UI:<port> DAP:<port>` in the footer bar, lights up the header/Mini-Rack **`[UI]`** button, and clicking **`[UI]`** (or pressing **`U`**) opens the Live Inspector Web UI using the monitor's active theme (or launches `ahk-mcp.exe --co-debug --standalone --open` if none is running).
