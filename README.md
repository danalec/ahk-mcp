<p align="center">
  <img src="resources/logo.png" width="128" height="128" alt="ahk-mcp" />
</p>

# ahk-mcp

[![License: AGPL-3.0 + Commercial](https://img.shields.io/badge/License-AGPL--3.0%20%2B%20Commercial-blue.svg)](LICENSE)

**An in-memory MCP debugger, flight recorder, hardware watchpoint & KeyHistory inspector, and browser Live Inspector for unmodified AutoHotkey (`v1.1`, `v2.0`, `v2.1-alpha`, `AutoHotkey_H v1/v2`) — plus AutoIt v3, AutoItX and Keysharp backends.**

Debug scripts silently with zero popup interruptions, visualize hotkeys and profiler hotspots live in your browser (**Evangelion UI** + 13 hardware themes), inspect processes with a floating VST patchbay monitor, or connect any MCP / DAP client cleanly.

- **Docs:** [`docs/setup-by-os.md`](./docs/setup-by-os.md) · **Live Inspector & DAP:** [`docs/interactive-debugger.md`](./docs/interactive-debugger.md)
- **Monitor Guide:** [`docs/monitor.md`](./docs/monitor.md) · **Tools (73 built-ins):** [`docs/configuration.md`](./docs/configuration.md)
- **Companion Rust interpreter:** [`danalec/ahk`](https://github.com/danalec/ahk) · **Downloads:** [GitHub Releases](https://github.com/danalec/ahk-mcp/releases/latest)

---

![AHK-MCP Live Inspector — Evangelion UI](./docs/images/live-inspector-eva.png)

![AHK-MCP Patchbay Monitor — Full VST Rack](./docs/images/ahk-mcp-monitor-eva.png)

![AHK-MCP Patchbay Monitor — Mini-Rack](./docs/images/ahk-mcp-monitor-eva-mini.png)

---

## Install

| Platform | Quickest install | Guide |
|---|---|---|
| **Windows 10/11** (Full Suite) | Download `-setup.exe` / `.msi` from [GitHub Releases](https://github.com/danalec/ahk-mcp/releases/latest), or run:<br>`irm https://raw.githubusercontent.com/danalec/ahk-mcp/main/install.ps1 \| iex` | [Windows guide](./docs/setup-by-os.md#1-windows-10--11-full-native-setup) |
| **Linux / macOS** (`ahk-mcp-monitor`) | `curl -fsSL https://raw.githubusercontent.com/danalec/ahk-mcp/main/install.sh \| sh` | [Linux & macOS guide](./docs/setup-by-os.md#3-linux--freebsd) |
| **Build from Source** (Windows MSVC + Rust) | `.\build.ps1 -WithMonitor` | [Setup by OS](./docs/setup-by-os.md) |

---

## Quick Start (3 steps)

1. **Get or link AutoHotkey runtimes** (auto-organized under `oracles\`, never bundled):

   ```powershell
   .\fetch-oracles.ps1 download all --pin-profiles --verify --smoke
   # Or map existing local installs:
   .\fetch-oracles.ps1 use v2="C:\Program Files\AutoHotkey\v2" h-v2="D:\Tools\AutoHotkey_H"
   ```

2. **Open the browser Live Inspector** (no IDE setup required):

   ```powershell
   .\ahk-mcp-ui.cmd
   # Or open the floating monitor and click [UI] (or press U):
   .\bin\ahk-mcp-monitor.exe --mini --theme eva
   ```

3. **Connect your MCP or DAP client** (Antigravity, Claude Desktop, Neovim, Zed):

   ```powershell
   # Low-token MCP server (9 core tools + search for all 73):
   .\bin\ahk-mcp.exe --tool-profile compact
   # Standalone DAP adapter, or Co-Debug (MCP + Browser UI + DAP TCP together):
   .\bin\ahk-mcp.exe --dap
   .\bin\ahk-mcp.exe --co-debug
   ```

Verify all 36 regression suites locally with `python -I test\run.py`.

---

## Highlights

- **Interactive Debugger, Native DAP & Live Inspector (`--dap`, `--ui`, `--co-debug`, `.\ahk-mcp-ui.cmd`)**: Speak native Debug Adapter Protocol (`Content-Length` stdio/TCP) for Neovim, Zed, or any DAP-compatible client — with `DR0–DR3` hardware Data Breakpoints, Live Watch, offline Time-Travel HTML / Speedscope export (`timeline_read`, `trace_export`), an embedded loopback HTTP/SSE Live Inspector (`debug_ui`) featuring all **14 `ahk-mcp-monitor` themes** (default **Evangelion UI**), a 1-click browser launcher ([`ahk-mcp-ui.cmd`](./ahk-mcp-ui.cmd) / [`scripts/launch-inspector.ps1`](./scripts/launch-inspector.ps1)), clickable **`[UI]`** shortcut in `ahk-mcp-monitor.exe`, and simultaneous **Multi-Client Co-Debugging** (MCP + DAP + Web UI) on the same session. See [docs/interactive-debugger.md](./docs/interactive-debugger.md).
- **Zero-Popup & Memory-Only GUI Debugging**: Intercepts `MsgBox`/error popups in-process and renders GUIs strictly in memory by default (`"Render Window Now"` / `gui_render` reveals windows on demand).
- **First-Class `key_history`, Hook Virtualization & `KeyManager.ahk`**: Allocation-free 4096-entry KeyHistory/Hotkey/Hook tracker (`key_history`), `block_hooks` virtualization, live `toggle_hooks`/`reclaim_hooks`, deterministic `WM_HOTKEY`/`KBDLLHOOKSTRUCT` dispatch, static + cross-script conflict detection, and a modular AHK v2 layer framework ([`tools/ahk/KeyManager.ahk`](./tools/ahk/README.md)).
- **Deep Live Instrumentation**: DBGp debugging (`eval`, `call`, conditional/hit-count/logpoints, live attach), inline prologue flight recorder & QPC profiler, Win32/COM/`DllCall` boundary tracing, `DR0–DR3` watchpoints, VEH crash telemetry, and optional [GhydraMCP](https://github.com/TeskesLab/GhydraMCP/) REST integration (recommended Ghidra bridge).
- **Context-Efficient MCP Aggregator (`73` built-in tools)**: `--tool-profile compact` shows **9 core tools** while keeping all 73 built-ins searchable via BM25/embedding `tool_search`, `ArtifactStore` RAM spilling (`artifact_query`), parallel DAG orchestration (`pipeline_run`), and upstream MCP aggregation (`<prefix>__<tool>`).
- **Hardened by Security 3-Lite & Native Packaging**: Elastic RAM Job limits, secret env-var sanitization, optional Low Integrity desktops (`S-1-16-4096`), `--lock-config`, and native WiX 7 `.msi` + dark-theme `-setup.exe` installers ([`packaging/README.md`](./packaging/README.md)).

---

## Documentation

| Guide | What's Inside |
|---|---|
| [Setup by OS](./docs/setup-by-os.md) | Prebuilt installers (`install.ps1` / `install.sh` / `-setup.exe`), **Windows**, **WSL2**, **Linux / FreeBSD**, **macOS**, and IDE configs |
| [Interactive Debugger & Multi-Client Co-Debugging](./docs/interactive-debugger.md) | 1-click browser launcher, 14 themes, Live Inspector (`--ui`), native DAP (`--dap`/`--dap-tcp`), Time-Travel export & Co-Debugging |
| [VST-Patchbay Monitor](./docs/monitor.md) | Floating Rust GUI (`ahk-mcp-monitor`), `[UI]` shortcut, 14 themes, Mini-Rack, CLI flags & tray controls |
| [Configuration & MCP Tools](./docs/configuration.md) | CLI flags, `oracles.json`, Tool RAG, Artifact Store, DAG pipelines, upstreams & all 73 tools |
| [Oracles & Verified Checksums](./docs/oracles-and-checksums.md) | `fetch-oracles.ps1`, custom install mapping, verified SHA-256 table & `profiles/*.json` |
| [Windows Installer Packaging](./packaging/README.md) | Building `.msi` and dark-theme `-setup.exe` with `packaging\build-installer.ps1` |
| [Architecture & Verification](./docs/architecture.md) | Native payload internals, IPC/DBGp invariants, side effects, build details & test suites |
| [AutoIt & AutoItX Backend](./docs/autoit-backend.md) | AutoIt v3 backend (`eval`/`call`/trace/debugger/watchpoints) + AutoItX `AU3_*` automation bridge, x64 & x86 |
| [Keysharp Backend](./docs/keysharp-backend.md) | Keysharp (.NET) backend: CLR bridge, collectible `eval` unload, inline hook virtualisation, DBGp & attach |
| [Security 3-Lite](./docs/security-3-lite.md) | Elastic memory limits, env sanitization, Low Integrity sandboxing & config/token hardening |
| [Rust `ahk` Interop](./docs/rust-ahk-mcp-integration.md) · [Context & DAG Design](./docs/context-and-dag-design.md) | Parity testing with sibling `ahk` and token-savings breakdown |

## License

- **`ahk-mcp`** is dual-licensed under **GNU AGPL-3.0-only** ([LICENSE](./LICENSE), [NOTICE](./NOTICE)) for open-source use, or a **commercial license** for closed-source / proprietary / SaaS deployments (contact `danalec@gmail.com`). It contains **zero AutoHotkey source code or binaries**.
- **Vanilla AutoHotkey & AutoHotkey_H** are licensed under `GPL-2.0-only` and are downloaded or linked separately by the user at runtime.
