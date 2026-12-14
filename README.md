# ahk-mcp

An in-memory MCP debugger, flight recorder, profiler, hardware watchpoint, key-hook inspector, and upstream MCP aggregator for **unmodified AutoHotkey** (`v1.1`, `v2.0`, `v2.1-alpha`, `AutoHotkey_H v1/v2`, x64/x86) and sibling Rust `ahk` runtimes.

![AHK-MCP Patchbay Monitor (Full VST Rack)](./docs/images/ahk-mcp-monitor.png)

![AHK-MCP Patchbay Monitor (Compact Mini-Rack)](./docs/images/ahk-mcp-monitor-mini.png)

*Optional floating VST-Patchbay monitor (`bin\ahk-mcp-monitor.exe`) — probes configured MCP servers in parallel with traffic-light semaphores, SHA-256 hash LEDs, RTT sparklines, and 14 hardware themes. See [docs/monitor.md](./docs/monitor.md).*

## Highlights

- **Interactive Debugger, Native DAP & Live Inspector (`--dap`, `--ui`, `--co-debug`, `.\ahk-mcp-ui.cmd`)**: Speak native Debug Adapter Protocol (`Content-Length` stdio/TCP) for VS Code / Antigravity / Cursor ([`editors/vscode/`](./editors/vscode/README.md)), Neovim, and Zed — with `DR0–DR3` hardware Data Breakpoints, Live Watch, offline Time-Travel HTML / Speedscope export (`timeline_read`, `trace_export`), an embedded loopback HTTP/SSE Live Inspector (`debug_ui`) featuring all **14 `ahk-mcp-monitor` themes** (default **Evangelion UI**), a 1-click browser launcher ([`ahk-mcp-ui.cmd`](./ahk-mcp-ui.cmd) / [`scripts/launch-inspector.ps1`](./scripts/launch-inspector.ps1)), clickable **`[UI]`** shortcut in `ahk-mcp-monitor.exe`, and simultaneous **Multi-Client Co-Debugging** (MCP + DAP + Web UI) on the same session. See [docs/interactive-debugger.md](./docs/interactive-debugger.md).
- **Zero-Popup & Memory-Only GUI Debugging**: Intercepts `MsgBox`/error popups in-process and renders GUIs strictly in memory by default, letting you inspect controls or show windows on demand via `gui_render`.
- **First-Class `key_history`, Hook Virtualization & `KeyManager.ahk`**: Allocation-free 4096-entry KeyHistory/Hotkey/Hook tracker (`key_history`), `block_hooks` virtualization, live `toggle_hooks`/`reclaim_hooks`, deterministic `WM_HOTKEY`/`KBDLLHOOKSTRUCT` injection, static + cross-script conflict detection, and a modular AHK v2 layer framework (`tools/ahk/KeyManager.ahk`).
- **Deep Live Instrumentation**: Interactive DBGp debugging (`eval`, `call`, conditional/hit-count breakpoints, live attach), inline prologue flight recorder & QPC profiler, Win32/COM/`DllCall` boundary tracing, `DR0`–`DR3` watchpoints, VEH crash telemetry, and optional GhydraMCP REST integration.
- **Context-Efficient MCP Aggregator**: Built-in `--tool-profile compact` (9 core tools out of 50 built-ins), BM25/hybrid `tool_search` + `tool_call`, LRU RAM `ArtifactStore` (`artifact_query`), parallel DAG orchestration (`pipeline_run`), and stdio/Streamable HTTP/TCP upstream aggregation.
- **Hardened by Security 3-Lite**: Elastic RAM Job limits, secret env-var sanitization, optional Low Integrity desktops (`S-1-16-4096`), and runtime config locking (`--lock-config`).

## Quick Start

> For platform-specific prerequisites, WSL2 interop path rules, Linux X11 / macOS headless monitor builds, and Antigravity / Claude Desktop config snippets, see **[Setup Guide by OS](./docs/setup-by-os.md)**.

1. **Build** (Windows 10/11 — requires Visual Studio Build Tools / MSVC x64 & x86):

   ```powershell
   .\build.ps1
   ```

2. **Get or link AutoHotkey runtimes** (auto-organized under gitignored `oracles\`, never bundled):

   ```powershell
   # Download verified upstream releases + run smoke check:
   .\fetch-oracles.ps1 download all --pin-profiles --verify --smoke

   # Or map existing local installations:
   .\fetch-oracles.ps1 use v2="C:\Program Files\AutoHotkey\v2" h-v2="D:\Tools\AutoHotkey_H"
   ```

3. **Run the MCP server** (optionally copy [`oracles.example.json`](./oracles.example.json) to `oracles.json`):

   ```powershell
   .\bin\ahk-mcp.exe
   # Low-token mode for IDE agents (exposes 9 core tools + tool_search):
   .\bin\ahk-mcp.exe --tool-profile compact
   ```

4. **Optional: build & launch the floating VST-Patchbay Monitor**:

   ```powershell
   .\monitor\build.ps1
   .\bin\ahk-mcp-monitor.exe --mini --theme nord
   ```

5. **Verify all 21 regression gates**:

   ```powershell
   python -I test\run.py
   ```

## MCP Tools Overview

`ahk-mcp` exposes **50 built-in tools** plus any aggregated `<prefix>__<tool>` upstreams. In `--tool-profile compact`, `tools/list` shows **9 core tools** (`version`, `check`, `run`, `oracle_config`, `key_history`, `tool_search`, `tool_call`, `artifact_query`, `pipeline_run`), while the remaining tools stay searchable via `tool_search` and callable via `tool_call` / `pipeline_run`.

See [Configuration & Full Tools Reference](./docs/configuration.md#exposed-mcp-tools-46-built-in--upstream-tools) for the complete catalog.

## Documentation

| Guide | What's Inside |
|---|---|
| [Setup by OS](./docs/setup-by-os.md) | Step-by-step setup for **Windows**, **WSL2**, **Linux / FreeBSD**, and **macOS**, plus IDE JSON configs |
| [Interactive Debugger & Multi-Client Co-Debugging](./docs/interactive-debugger.md) | Native DAP (`--dap`/`--dap-tcp`), VS Code / Antigravity extension, Embedded Live Inspector (`--ui`), Time-Travel export & Multi-Client Co-Debugging (MCP + DAP + Web UI) |
| [Architecture & Verification](./docs/architecture.md) | Native payload internals, IPC/DBGp invariants, side effects, build details, and all test suites |
| [Configuration & MCP Tools](./docs/configuration.md) | CLI flags, `oracles.json`, Tool RAG, Artifact Store, DAG pipelines, upstreams, and all 50 tools |
| [Oracles & Verified Checksums](./docs/oracles-and-checksums.md) | `fetch-oracles.ps1`, custom install mapping, verified SHA-256 table, and `profiles/*.json` |
| [VST-Patchbay Monitor](./docs/monitor.md) | Building, launching, CLI flags, themes, and hotkeys for `bin/ahk-mcp-monitor.exe` |
| [Security 3-Lite](./docs/security-3-lite.md) | Elastic memory limits, env sanitization, Low Integrity sandboxing, and config/token hardening |
| [Rust `ahk` Interoperability](./docs/rust-ahk-mcp-integration.md) | Schema parity and dual-server workflow with the sibling Rust `ahk` runtime |
| [Context & DAG Design](./docs/context-and-dag-design.md) / [Token Reduction Summary](./docs/token-reduction-architecture.md) | Architecture and token-savings breakdown for RAG, Artifact Store, and DAG orchestration |
| [Source & Tooling Guides](./src/README.md) | [src/README.md](./src/README.md) (C++ modules), [tools/README.md](./tools/README.md) (profilers/fetchers), [tools/ahk/README.md](./tools/ahk/README.md) (`KeyManager.ahk`) |

## License

- **`ahk-mcp`** is licensed under the **Apache License, Version 2.0** ([LICENSE](./LICENSE), [NOTICE](./NOTICE)) and contains **zero AutoHotkey source code or binaries**.
- **Vanilla AutoHotkey & AutoHotkey_H** are licensed under `GPL-2.0-only` and are downloaded/supplied separately by the user at runtime.
