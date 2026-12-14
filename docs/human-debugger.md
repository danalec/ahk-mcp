# Human Debugger, Live Inspector, Time-Travel & Co-Debugging

`ahk-mcp` pairs its in-process instrumentation engine (`eval_bridge`, `DR0–DR3` hardware watchpoints, `key_tracker`, `iat_shield`, `tracer`) with five human-facing debugging interfaces that can run standalone or **simultaneously alongside an AI agent on the exact same session**.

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

### Editor Configurations

#### VS Code / Antigravity / Cursor (`editors/vscode/`)

Install the zero-dependency extension from [`editors/vscode/`](../editors/vscode/README.md) (no `npm install` required). Example `.vscode/launch.json`:

```json
{
  "version": "0.2.0",
  "configurations": [
    {
      "type": "ahk-mcp",
      "request": "launch",
      "name": "AHK: Launch Current Script",
      "program": "${file}",
      "interpreter": "v2.1",
      "suppressDialogs": true,
      "trace": true
    },
    {
      "type": "ahk-mcp",
      "request": "attach",
      "name": "AHK: Attach to Running Process",
      "processId": "${command:ahk-mcp.pickProcess}",
      "pauseOnAttach": true
    },
    {
      "type": "ahk-mcp",
      "request": "attach",
      "name": "AHK: Co-Debug Active AI Session",
      "sessionId": "${command:ahk-mcp.pickSession}",
      "coDebug": true
    }
  ]
}
```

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

Start the loopback-only HTTP/1.1 + SSE dashboard directly via CLI (`--ui 7331` / `--co-debug`) or dynamically from any MCP session via `debug_ui`:

```json
{ "tool": "debug_ui", "arguments": { "action": "start", "ui_port": 7331, "dap_port": 4711, "open_browser": true } }
```

Security defaults:
- Binds strictly to `127.0.0.1` and rejects non-loopback `Host` headers (`403 Forbidden`) to prevent DNS rebinding.
- Generates a random 32-hex `X-AHK-Token` required on all `POST /api/tool` requests (`401 Unauthorized` without token).

Panels in the zero-CDN offline SPA (`http://127.0.0.1:<port>/`):
1. **Co-Debug Control Bar**: Live session selector, `+ Launch`, 1-click **Attach PID** (`debug_processes`), `Continue` / `Pause` / `Step Over` / `Step Into` / `Step Out` / `Detach` / `Terminate`, and SSE live status indicator.
2. **Hotkey & Key Timeline**: Live stream of keyhooks, hotkeys, static/live conflicts, emergency **Disable Hooks / Enable Hooks / Reclaim Hooks**, and **Replay Key**.
3. **Headless Dialogs & Memory GUIs**: Intercepted `MsgBox`/error popups and memory-only `Gui` windows with **"Renderizar janela agora"** (`gui_render show/hide`).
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

## 4. Human + AI Co-Debugging & Monitor Bridge

When `--co-debug` or `debug_ui(action="start", dap_port=4711)` is active, `ahk-mcp.exe` writes `%LOCALAPPDATA%\ahk-mcp\live-hub.json` (cleaned automatically on exit):

- **AI Agent (MCP stdio)** + **Editor (TCP DAP)** + **Live Inspector (HTTP/SSE)** all operate on the exact same `session_id` (`dbg-1`, ...). Disconnecting a Co-Debug DAP client or closing a browser tab leaves the MCP session alive.
- **`ahk-mcp-monitor.exe`** detects `live-hub.json` automatically, shows `[U] UI:<port> DAP:<port>` in the footer bar, and pressing **`U`** opens the Live Inspector Web UI in your browser.
