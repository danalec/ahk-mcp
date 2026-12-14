# AutoHotkey (`ahk-mcp`) Extension for VS Code, Antigravity & Cursor

Native Debug Adapter Protocol (`ahk-mcp --dap` / `--dap-tcp`) integration with zero external npm dependencies.

## Features

- **Launch & Breakpoints**: Line breakpoints, fast compiled conditions (`i == 5`), hit counts (`>= 5`), and logpoints in the Debug Console.
- **Hardware Watchpoints (`DR0–DR3`)**: Right-click any variable -> **Break on Value Change** (`setDataBreakpoints`).
- **Live Debug Console & REPL**: Evaluate AHK expressions (`hits.Length`, `obj.Prop`) even while running without pausing, or run `:keys`, `:hotkeys`, `:hooks off`, `:inject ^+k`, `:dialogs`, `:gui show`, `:trace`, `:export`.
- **Suppressed Dialogs**: Captured `MsgBox` / error dialogs appear cleanly in the Debug Console instead of stealing OS focus.
- **Multi-Client Co-Debugging (MCP + DAP + Web UI)**: Attach directly to an active MCP session (`AHK: Co-Debug Active Session`) via `%LOCALAPPDATA%\ahk-mcp\live-hub.json`.

## Quick Install

Symlink or copy `editors/vscode` into your editor's extensions directory (no `npm install` needed):

```powershell
# VS Code
New-Item -ItemType SymbolicLink -Path "$env:USERPROFILE\.vscode\extensions\ahk-mcp-debug" -Target "C:\path\to\ahk-mcp\editors\vscode"

# Cursor
New-Item -ItemType SymbolicLink -Path "$env:USERPROFILE\.cursor\extensions\ahk-mcp-debug" -Target "C:\path\to\ahk-mcp\editors\vscode"
```

Or launch directly from the VS Code Extension Host (`F5` inside `editors/vscode`).

## Example `.vscode/launch.json`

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
      "stopOnEntry": false,
      "suppressDialogs": true,
      "trace": true
    },
    {
      "type": "ahk-mcp",
      "request": "attach",
      "name": "AHK: Co-Debug Active Session",
      "sessionId": "${command:ahk-mcp.pickSession}",
      "coDebug": true
    }
  ]
}
```
