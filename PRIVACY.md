# Privacy Policy — `ahk-mcp` (`danalec.ahk-mcp`)

Effective date: 2026-12-20

`ahk-mcp` (`ahk-mcp.exe`, `ahk-mcp-launch-{x64|x86}.exe`, `ahk-mcp-agent-{x64|x86}.dll`, `ahk-mcp-keysharp-bridge.dll`, `ahk-mcp-monitor.exe`) is designed as a local-first debugging and inspection suite.

## 1. No Telemetry or Tracking

`ahk-mcp` does **not** collect telemetry, analytics, crash reports, usage metrics, or advertising identifiers, and does **not** phone home to any developer-controlled server.

## 2. Local Processing & Data Stored on Your Device

All script execution, runtime inspection, UI Automation reading, dialog interception, key history capture, trace/profile ring buffers, and crash telemetry remain **locally on your machine**:

- **Runtime state & preferences**:
  - `%LOCALAPPDATA%\ahk-mcp\live-hub.json` (loopback Live Inspector discovery metadata, deleted on hub exit).
  - Monitor UI settings (`state.json`) and optional local artifact store / rotating debug journals when enabled.
  - Optional user-downloaded runtime binaries and profiles under your configured `oracles/` directory.
- **Local IPC by default**:
  - MCP communication runs over stdio by default.
  - Agent IPC uses per-session Windows named pipes (`\\.\pipe\ahk-mcp-...`).
  - DBGp, DAP co-debugging, and the Live Inspector Web UI bind strictly to loopback (`127.0.0.1`) with per-session authentication tokens on the Web UI.

Script contents, variables, key history, UI trees, and captured dialogs never leave your device unless you explicitly configure an external endpoint or upstream server.

## 3. Optional Network & External Connections

Normal local debugging, checking, and monitoring make **no** outbound network requests. Network access occurs only when you explicitly invoke or configure an opt-in feature:

- **Runtime & docs fetchers** (`fetch-oracles.ps1`, `tools/fetch_oracles.py`, `tools/fetch_docs.py`): download official AutoHotkey, Keysharp, AutoIt, LSP, or documentation archives from their upstream hosts (e.g., GitHub) upon user command.
- **Optional HTTP MCP transport** (`--http-mcp` / `AHK_MCP_HTTP_MCP`): disabled by default; loopback + token by default unless explicitly bound elsewhere.
- **User-configured upstream MCP servers** (`upstreams` / `mcpServers`): connects only to servers you explicitly register in your config.
- **Optional GhydraMCP REST bridge**: probes local `127.0.0.1:8192..8207` or an explicit `GHYDRA_MCP_URL` you configure.
- **Optional semantic embedding endpoint**: used by `tool_search` only when you explicitly configure an `embedUrl`.

## 4. Deleting Local Data

You can remove all locally stored data at any time:

- Uninstall via Windows **Apps & Features** or `winget uninstall danalec.ahk-mcp`.
- Delete `%LOCALAPPDATA%\ahk-mcp\` and any user-managed `oracles/` directory or custom config files (`oracles.json`).

## 5. Contact

Questions or privacy concerns can be reported at [https://github.com/danalec/ahk-mcp/issues](https://github.com/danalec/ahk-mcp/issues).
