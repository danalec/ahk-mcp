# ahk-mcp Blueprint

## System Overview
In-memory MCP debugger, flight recorder, profiler, hardware watchpoint, crash telemetry, and optional GhydraMCP reverse-engineering supervisor for **unmodified vanilla AutoHotkey** (`v1.1`, `v2.0`, `v2.1-alpha`, `AutoHotkey_H v1/v2`, x64 and x86).

- **`bin/ahk-mcp.exe` (x64)**: MCP JSON-RPC 2.0 stdio server and **upstream MCP aggregator** (`--upstream` / `upstreams` / `upstream_config`: stdio, Streamable HTTP, TCP), **context & orchestration layer** (`--tool-profile full|compact`, `ToolIndex` BM25 + optional WinHTTP semantic rerank via `tool_search`/`tool_call`, LRU RAM `ArtifactStore` + `--max-inline-bytes`/`--artifacts-dir` via `artifact_query`, and parallel `DagExecutor` via `pipeline_run` + config `pipelines` presets), multi-oracle router (`auto`, `v1`, `v1-x86`, `v2`, `v2.1`, `v2.1-x86`, `h-v1`, `h-v2`, `rust-v1`, `rust-v2`, `rust-v2.1`, `rust-h1`, `rust-h2`, plus `--config` / `AHK_MCP_CONFIG` / `oracles.json`, `--oracle` / `AHK_MCP_ORACLE_*`, `--hash` / `AHK_MCP_HASH_*`, and live `oracle_config`), isolated Win32 Desktop + Job Object supervisor, embedded loopback `127.0.0.1:0` DBGp server (supporting both vanilla AHK and Rust `ahk --debug`), diff-trace & matrix comparator (`diff_trace`, `probe_matrix`), optional WinHTTP GhydraMCP REST client (`--ghydra-url` / `GHYDRA_MCP_URL` / auto-discovery `127.0.0.1:8192..8207`), and built-in `RustAhkClient` MCP bridge (`--rust-ahk` / `--rust-ahk-tcp` / `rust_ahk_surface`).
- **`bin/ahk-mcp-launch-x64.exe` & `bin/ahk-mcp-launch-x86.exe`**: Architecture-matched launchers & live-process attachers spawning suspended targets or opening running AutoHotkey PIDs and injecting the matching payload DLL.
- **`bin/ahk-mcp-agent-x64.dll` & `bin/ahk-mcp-agent-x86.dll`**: Clean-room in-process payload providing:
  - Synchronous IAT dialog suppression, memory-only GUI interception (`CreateWindowEx*`/`ShowWindow*`/`SetWindowPos`/`GetOpenFileName*`/`GetSaveFileName*`) with on-demand `gui_render`, allocation-free 4096-entry KeyHistory/Hotkey/Hook ring (`SetWindowsHookEx*`, `RegisterHotKey`, `SendInput`, `keybd_event`, `PostMessage*`) with optional `block_hooks` virtualization, live `toggle_hooks`/`reclaim_hooks`, deterministic `inject` (`WM_HOTKEY`/`KBDLLHOOKSTRUCT`), & CRT/kernel exit trace flush (`MessageBox*`, `DialogBox*`, `TaskDialogIndirect`, `ExitProcess`, `exit`, `_exit`)
  - 3-tier memory discovery (SHA-256 JSON profile in `profiles/` -> `.rdata`/`.text` XRef scanner -> capability bitmap)
  - Clean-room x64 & x86 instruction-length decoder & inline prologue hooks on `Debugger::PreExecLine` and x64 `PreThrow` (SPSC ring flight recorder, `call_enter`/`call_leave` edges, exclusive + inclusive `callHotspots` QPC profiler, conditional/hit-count/logpoint rules)
  - Opt-in Enter+Exit Win32/COM/`DllCall` boundary IAT tracing (`file`, `window`, `registry`, `dll`, `process`, `com`) capturing `ret`, `lastError` (`A_LastError`-preserving), and `durationUs`
  - Main-thread safepoint dispatcher (`WndProc` subclass + `PreExecLine` + DBGp `status` hook), COM `IDispatch::Invoke` function caller (`call`), live expression evaluator (`eval`), target PE/memory inspection (`modules_list`, `memory_read`), and `AHK_ATTACH_DEBUGGER` live DBGp attach/detach
  - Vectored Exception Handler (`veh_guard`) for `DR0`–`DR3` hardware watchpoints and native fault crash telemetry (registers, module+RVA backtrace, current AHK line, recent ring trace)

## Local Interface & Invariants
- **Interface**:
  - `.\build.ps1 [-Vcvars64 <path>] [-Vcvars32 <path>]` — locates Visual Studio via `Find-VsRoot` (`vswhere.exe` or hardcoded VS paths), safely renames any locked `bin\ahk-mcp.exe` before linking, and builds 5 MSVC static-CRT (`/MT`, `/std:c++17`, `/O2`, `/W3`, `/EHsc`, `UNICODE`, `WIN32_LEAN_AND_MEAN`, `NOMINMAX`) targets: `ahk-mcp.exe`, `ahk-mcp-launch-x64.exe`, `ahk-mcp-agent-x64.dll`, `ahk-mcp-launch-x86.exe`, and `ahk-mcp-agent-x86.dll` `[build.ps1:$Vcvars64]`, `[build.ps1:$Vcvars32]`, `[build.ps1:Find-VsRoot]`, `[build.ps1:$cflags]`, `[build.ps1:$commonSrc]`.
- **Invariants**:
  - Halts immediately on errors (`$ErrorActionPreference = 'Stop'`), verifies both `vcvars64.bat` and `vcvars32.bat` exist (`Test-Path`), resets `$env:PATH` to `"$env:SystemRoot\System32;$env:SystemRoot"` to stay within `cmd.exe` environment limits, checks `$LASTEXITCODE` for both x64 and x86 batches, and always restores directory state and removes temporary batch files in `finally` `[build.ps1:$ErrorActionPreference]`, `[build.ps1:Test-Path]`, `[build.ps1:$env:PATH]`, `[build.ps1:$LASTEXITCODE]`, `[build.ps1:finally]`.
- **Side Effects**:
  - Creates `bin`, `bin\obj64`, and `bin\obj86`, overwrites `$env:PATH` in the active PowerShell session, writes/removes temporary ASCII `.cmd` build scripts in `$env:TEMP`, emits compiled `.obj`/`.exe`/`.dll`/`.lib`/`.exp` artifacts into `bin\`, and prints built binary sizes to stdout `[build.ps1:New-Item]`, `[build.ps1:Set-Content]`, `[build.ps1:cmd]`, `[build.ps1:Write-Host]`.

## Subdirectories & System Boundaries
- `src`: [./src/README.md](./src/README.md) - Native C++17 hub, injectors, in-process payloads, and shared Win32/IPC/JSON/PE foundation.
- `tools`: [./tools/README.md](./tools/README.md) - Oracle GitHub downloader (`tools/fetch_oracles.py` / `fetch-oracles.ps1`) & offline PE RVA/offset profiler (`tools/probe_profile.py`) outputting Tier-1 JSON profiles to `profiles/`; [./tools/ahk/README.md](./tools/ahk/README.md) - Modular AutoHotkey v2 Keybinding Layer, Conflict Detection & KeyHook Manager (`tools/ahk/KeyManager.ahk`, `KeyManagerDemo.ahk`).
- `docs`: [./docs/security-3-lite.md](./docs/security-3-lite.md) - Security 3-Lite hardening guide across `ahk-mcp` and Rust `ahk` (elastic RAM, env sanitization, Low Integrity, config lock, `#Include` confinement, TCP `--serve` handshake); [./docs/rust-ahk-mcp-integration.md](./docs/rust-ahk-mcp-integration.md) - MCP interoperability guide, schema matrix, and dual-server differential workflow with the sibling Rust `ahk` (`--mcp` / `--serve`) project; [./docs/context-and-dag-design.md](./docs/context-and-dag-design.md) - Phased architecture spec for progressive Tool RAG (`tool_search`), Artifact Store (`artifact_query`), and declarative DAG orchestration (`pipeline_run`); [./docs/token-reduction-architecture.md](./docs/token-reduction-architecture.md) - Portuguese architectural summary of how Tool RAG, DAG (`pipeline_run`), Artifact Store (`artifact_query`), and MCP work together to cut LLM token consumption.

## Global Invariants
- **Cross-Process Architecture Match & Config Contract**: `injector.cpp` stamps `ipc::InjectConfig` (`magic = 0x41484B4Du`, `version = 1`), enforces strict 32-bit/64-bit parity between injector, target binary (`pe::InspectFile` / `pe::ProcessBitness`), and payload DLL, and `payload!Start` rejects mismatched configs and starts at most once `[ipc.h:InjectConfig]`, `[injector.cpp:wmain]`, `[dllmain.cpp:Start]`.
- **Framed Wire & Socket Contracts**: Named-pipe RPC messages use 4-byte `uint32_t` length prefixes bounded by `kMaxFrameBytes` (32 MiB) over overlapped I/O (`CancelIoEx` on cancel), while `DbgpServer` binds strictly to `127.0.0.1:0` with `<decimal_length>\0<xml>\0` framing `[ipc.cpp:WritePipeFrame]`, `[ipc.cpp:ReadPipeFrame]`, `[dbgp_server.cpp:DbgpServer::Listen]`, `[dbgp_server.cpp:DbgpServer::ReaderLoop]`.
- **Terminal State & Thread-Safety**: `SessionManager`/`DebugSession` never let DBGp/wait callbacks overwrite `"exited"`, `"crashed"`, or `"detached"`, and `Close(!attached)` drains I/O before joining threads `[session.cpp:SessionManager::LaunchDebug]`, `[session.cpp:DebugSession::Close]`; `veh_guard` suppresses handling inside `tracer::IsInsideSafeProbe()` and reports fatal crashes at most once `[veh_guard.cpp:VehHandler]`.
- **Lock-Free Hot Path & Coordinator Handoff**: `HandlePreExecLine` writes `TraceEvent` records via `PushLineEventFast` (coordinated against `ReconfigureRingLocked` via `g_ring_writers`/`g_ring_reconfiguring`), profiles `file_idx == 0 && line_num < 16384` in flat `g_fast_prof`, and dispatches cross-thread safepoints at most once via `MainDispatchTask::claimed` `[tracer.cpp:PushLineEventFast]`, `[tracer.cpp:HandlePreExecLine]`, `[inspector.cpp:RunTaskIfUnclaimed]`.

## Global Side Effects
- **OS Isolation & Process Lifecycle**: Hub one-shot/debug launches create temporary `.ahk`/`.json` files in `%TEMP%`, isolated Win32 desktops (`ahk-mcp-os`, `ahk-mcp-dbg`), `KILL_ON_JOB_CLOSE` Job Objects, named pipes, loopback sockets, and child/attached AutoHotkey processes (`SuspendThread`/`CreateRemoteThread` injection) `[desktop.cpp:ScopedDesktop::Create]`, `[desktop.cpp:ScopedJob::Create]`, `[session.cpp:SessionManager::RunOneShot]`, `[injector.cpp:InjectAndStart]`.
- **Target Process Memory & Hook Mutations**: Payload DLL patches host IAT entries (`MessageBox*`, `DialogBox*`, `TaskDialogIndirect`, `ExitProcess`, `exit`, `_exit`, plus opt-in Win32 I/O APIs), allocates near RWX trampolines (`PreExecLine`, DBGp `status`), subclasses the main `"AutoHotkey"` window `GWLP_WNDPROC`, registers a first-chance VEH handler, and programs `DR0`–`DR3` thread debug registers `[iat_shield.cpp:Install]`, `[trampoline.cpp:Install]`, `[inspector.cpp:EnsureMainWindowSubclass]`, `[veh_guard.cpp:ApplyDebugRegistersToThread]`.
- **External Network Side Effects**: When configured or discovered on `127.0.0.1:8192..8207`, `GhydraClient` issues WinHTTP requests to GhydraMCP and `SyncCrash` writes EOL comments (`POST /comments`) into the active Ghidra program `[ghydra_client.cpp:HttpRequestRaw]`, `[ghydra_client.cpp:GhydraClient::SyncCrash]`.

## License & Non-Redistribution
- **`ahk-mcp` is licensed under the Apache License, Version 2.0** ([LICENSE](./LICENSE), [NOTICE](./NOTICE)) and contains **zero AutoHotkey source code or binaries**.
- **Vanilla AutoHotkey and AutoHotkey_H are licensed under GNU GPL v2** (`GPL-2.0-only`) and are **never redistributed** in this repository or its releases. Users obtain official interpreters directly from upstream; `ahk-mcp.exe` inspects and instruments user-supplied binaries at runtime and verifies their SHA-256 checksums against `profiles/*.json`.

## Verified Latest Binary Checksums
`OracleRouter::LoadProfiles` loads `profiles/*.json` and matches user-supplied `AutoHotkey*.exe` binaries by SHA-256 (`checksumMatched`, `isLatestChecksum`, `latestChecksums` returned by MCP tool `version`):

| Oracle | Latest Version | Bits | SHA-256 | Upstream Release |
|---|---|---|---|---|
| `v1` | `1.1.37.02` | `64` | `effdea83c6b7a1dc2ce9e9d40e91dfd59bed9fcbd580903423648b7ca97d9696` | https://github.com/AutoHotkey/AutoHotkey/releases/tag/v1.1.37.02 |
| `v1-x86` | `1.1.37.02` | `32` | `ba35b8b4346b79b8bb4f97360025cb6befaf501b03149a3b5fef8f07bdf265c7` | https://github.com/AutoHotkey/AutoHotkey/releases/tag/v1.1.37.02 |
| `v2` | `2.0.33` | `64` | `b16d6e9ae90ac154a0940139cfeb0874ebab7eec4e4972fb181be42282ab57e9` | https://github.com/AutoHotkey/AutoHotkey/releases/tag/v2.0.33 |
| `v2-x86` | `2.0.33` | `32` | `bc7a4787bdad2cf0ac078463ae333b215b460ba5e446e785205640a876a3b952` | https://github.com/AutoHotkey/AutoHotkey/releases/tag/v2.0.33 |
| `v2.1` | `2.1-alpha.40` | `64` | `f4ff64aa9c31406a41737602ece5620f22802b31522337996b4a18981d4489e8` | https://github.com/AutoHotkey/AutoHotkey/releases/tag/v2.1-alpha.40 |
| `v2.1-x86` | `2.1-alpha.40` | `32` | `b4f8d5e4e9111287703729cdf113b9950a33115f22189afdb1fe207d1a25451d` | https://github.com/AutoHotkey/AutoHotkey/releases/tag/v2.1-alpha.40 |
| `h-v1` | `1.1.37.02-H` | `64` | `0041408abe8d4f48141c954d1ce9f64746907541329bee681197cf90c3db9edb` | https://github.com/HotKeyIt/ahkdll-v1-release |
| `h-v1-x86` | `1.1.37.02-H` | `32` | `9c3d655b5ce6a137ba2748c1ffb51bf0638c494b5d43b2c414fcc3c23b6e1127` | https://github.com/HotKeyIt/ahkdll-v1-release |
| `h-v2` | `2.0-H` | `64` | `0ae1e8d420ef24237bfe05a90003c55215587004d528b7e2fe88b3c1270f214b` | https://github.com/HotKeyIt/ahkdll-v2-release |
| `h-v2-x86` | `2.0-H` | `32` | `798263fb593108af050e7195215f08730676e0fb0eedc9cf832235fa8dbd7126` | https://github.com/HotKeyIt/ahkdll-v2-release |

## Build & Profiles

Requires Visual Studio Build Tools / MSVC (x64 & x86):

```powershell
.\build.ps1
```

## Floating VST-Patchbay MCP Semaphore Monitor (`bin/ahk-mcp-monitor.exe`)

A separate, zero-dependency Rust (`#![no_std]` core + Win32 GDI/layered window & runtime-`dlopen` X11 backend) floating GUI tool under `monitor/` that probes configured MCP servers in parallel (`mcp_config.json`, `oracles.json`) and draws their live input/output routing topology, 3-lamp traffic-light semaphores, SHA-256 binary-hash match & syntax-parity LEDs, RTT oscilloscope sparklines, and animated Bezier patch cables like a VST audio rack:

```powershell
# Build bin\ahk-mcp-monitor.exe:
.\monitor\build.ps1

# Launch floating VST patchbay window (AHK ecosystem by default; [F] toggles ALL):
.\bin\ahk-mcp-monitor.exe
.\bin\ahk-mcp-monitor.exe --mini --theme nord

# Headless CLI semaphore/hash/parity check, JSON report, or 24-bit BMP snapshot:
.\bin\ahk-mcp-monitor.exe --check --smoke
.\bin\ahk-mcp-monitor.exe --all --json --smoke
.\bin\ahk-mcp-monitor.exe --dump-bmp patchbay.bmp --dump-mini-bmp mini.bmp
```

Features & controls:
- **Themes & Chassis**: 4 themes (`[T]`: Obsidian, VintageAmber, NordStudio, HighContrastOled), brushed gradient aluminum + drop shadow, `[M]` Compact Mini-Rack (`560x48`), `Ctrl +/-/0` zoom (`85..150%`), `Alt+Wheel` opacity, `Ctrl+Alt+M` global show/hide + dynamic notification-area semaphore tray icon, and per-monitor position persistence (`state.json`).
- **Diagnostics**: `[R]` / `[F5]` re-probe (`--probe-lazy` includes slow `npx`/`uvx` servers), `[S]` / `--smoke` live syntax-check parity runner (`x := 1 + 1`), `[F]` toggle `AHK`/`ALL`, `[A]` cycle auto-reprobe interval (`0|15|30|60s`), automatic file watcher (`mcp_config.json`, `oracles.json`, binaries), `[Tab]` / `[TOOLS]` paginated tool inspector, `Ctrl+C` copy diagnostics, `[O]` open binary folder, `[P]` pin topmost, right-click card menu, `[Esc]` quit.

## Fetching & Organizing AutoHotkey Binaries

`ahk-mcp` never bundles or tracks AutoHotkey executables in Git. Use `fetch-oracles.ps1` / `tools/fetch_oracles.py` to download and organize upstream releases from GitHub into `oracles\<family>\` (gitignored, auto-discovered by `OracleRouter`, or overridden via `AHK_MCP_ORACLES_DIR`) — or point to custom local installations:

```powershell
# Download verified Tier-1 releases (v1, v2, v2.1, h-v1, h-v2) + smoke-test live injection:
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

To regenerate or verify Tier-1 PE offset profiles in `profiles/` from local unmodified binaries:

```powershell
python tools\probe_profile.py
python tools\probe_profile.py --verify "C:\Program Files\AutoHotkey\v2\AutoHotkey64.exe"
python tools\probe_profile.py --set-hash v2=<64-hex-sha256>
python tools\probe_profile.py --binary custom-v2=C:\path\AutoHotkey64.exe --oracle v2 --dialect v2 --version 2.0.34 --latest
```

Included verified profiles in `profiles/`:
- `ahk-v1.1.37.02-x64.json`, `ahk-v1.1.37.02-x86.json`
- `ahk-v2.0.33-x64.json`, `ahk-v2.0.33-x86.json`
- `ahk-v2.1-alpha.40-x64.json`, `ahk-v2.1-alpha.40-x86.json` (latest), plus `ahk-v2.1-alpha.39-x64.json`, `ahk-v2.1-alpha.39-x86.json`
- `ahk-h-v1-x64.json`, `ahk-h-v1-x86.json`, `ahk-h-v2-x64.json`, `ahk-h-v2-x86.json`

## MCP Usage & Custom Oracle/Hash Configuration

```powershell
.\bin\ahk-mcp.exe
```

Copy [`oracles.example.json`](./oracles.example.json) to `oracles.json` (gitignored, auto-loaded at startup) or pass explicit flags/environment variables (precedence: live `oracle_config` > CLI `--oracle`/`--hash` > env `AHK_MCP_ORACLE_*`/`AHK_MCP_HASH_*` > `--config`/`AHK_MCP_CONFIG`/`oracles.json` > auto-discovery):
- `--config <path>` or `AHK_MCP_CONFIG=<path>` (defaults to `<repo>\oracles.json` if present)
- `--oracle <name>=<path>` (repeatable) or `AHK_MCP_ORACLE_<NAME>=<path>` (`V1`, `V1_X86`, `V2`, `V2_X86`, `V21`, `V21_X86`, `HV1`, `HV1_X86`, `HV2`, `HV2_X86`)
- `--hash <name>=<sha256>` (repeatable) or `AHK_MCP_HASH_<NAME>=<sha256>`
- `--profiles-dir <dir>`
- `--ghydra-url http://127.0.0.1:8192` or `GHYDRA_MCP_URL` (auto-probes `127.0.0.1:8192..8207` when unset)
- `--rust-ahk <exe>` or `AHK_MCP_RUST_AHK` (auto-discovers `..\ahk\target\release\ahk.exe`), plus `--rust-ahk-tcp <host:port>` / `--rust-ahk-token <tok>` / `--token-file <path>` (`AHK_MCP_RUST_TCP` / `AHK_MCP_TOKEN` / `AHK_MCP_TOKEN_FILE`)
- **Security 3-Lite flags / env / `"security"` config block**:
  - `--mem-limit <spec>` / `AHK_MCP_MEM_LIMIT` / `security.memoryLimit` (default `"auto"`: 70% available physical RAM capped at avail − 4 GiB OS headroom and clamped between 2 GiB floor and 80% total RAM; also `<N>%`, `<N>[K|M|G]`, `"unlimited"`)
  - `--max-procs <N>` / `AHK_MCP_MAX_PROCS` / `security.activeProcessLimit` (default `32`), `--no-ui-restrictions` / `AHK_MCP_UI_RESTRICTIONS`
  - `--lock-config` / `AHK_MCP_LOCK_CONFIG` / `security.lockConfig` (blocks `oracle_config` mutations and `upstream_config` add/remove/save, allowing only `get`/`list`)
  - `--low-integrity` / `AHK_MCP_LOW_INTEGRITY` / `security.lowIntegrity` (spawns target workers with Low Mandatory Integrity `S-1-16-4096` on `S:(ML;;;;;LW)` desktops)
  - `--no-sanitize-env` / `AHK_MCP_SANITIZE_ENV` / `security.sanitizeEnv` (default `true`: strips `*TOKEN*`, `*SECRET*`, `*API_KEY*`, credentials from spawned targets)
  - `--rust-ahk-sha256 <hex>` / `AHK_MCP_RUST_AHK_SHA256` / `security.rustAhkSha256` and `--no-rust-desktop-isolation` / `security.isolateRustDesktop`
- **Live runtime updates (`oracle_config`)**: inspect, set, swap hashes (`sha256` or `adopt_current_hash: true`), clear back to defaults, reload `profiles/*.json`, or persist changes to `oracles.json` without restarting `ahk-mcp.exe`.
- `--upstream <name>=<command line | http(s)://url | tcp://host:port | {json spec}>` (repeatable) — aggregate a third-party MCP server (see below).
- `--tool-profile <full|compact>` or `AHK_MCP_TOOL_PROFILE` (or `"toolProfile"` in `oracles.json`; defaults to `full`): `compact` limits `tools/list` to 9 core tools (`version`, `check`, `run`, `oracle_config`, `key_history`, `tool_search`, `tool_call`, `artifact_query`, `pipeline_run`) while keeping all 46 built-ins and `"exposure": "deferred"` upstream tools searchable via `tool_search` and callable via `tool_call` / `pipeline_run`.
- `--max-inline-bytes <bytes>` or `AHK_MCP_MAX_INLINE_BYTES` (defaults to `12288` in `compact` profile, `0`/disabled in `full` unless configured via `"artifacts": { "maxInlineBytes": ... }`), `--max-artifact-bytes <bytes>` (default 64 MiB LRU RAM cap), and `--artifacts-dir <dir>` / `AHK_MCP_ARTIFACTS_DIR` (optional disk persistence for cross-process `artifactId` sharing). Pass `"inline": true` on any `tools/call` to bypass spilling.

### Context-Efficient Tool RAG, Artifact Store & Declarative DAG (`tool_search`, `artifact_query`, `pipeline_run`)

- **Tool RAG (`tool_search` + `tool_call`)**: Built-in `< 1 ms` BM25 index splitting `snake_case`, `camelCase`, dots, and `__` prefixes with domain tag enrichment and wildcard matching (`ghydra_*`), plus optional WinHTTP rerank against an OpenAI-compatible `/v1/embeddings` endpoint (`"rag": { "embedUrl", "embedModel", "mode", "topK" }` in `oracles.json`, falling back silently to BM25 if offline).
- **Ephemeral Artifact Store (`artifact_query`)**: Automatically spills oversized tool/upstream replies above `maxInlineBytes` into an LRU-bounded RAM store (`art-0001`, ...), returning a compact envelope (`artifactId`, `totalBytes`, `stats`, `summary`). Query stored artifacts via `mode`: `stats`, `slice` (`path?`, `offset`, `limit`), `path` (dot/bracket/slice selectors e.g. `trace.events[0..5]`), `search` (BM25 or `regex: true`), or `list: true`.
- **Declarative DAG (`pipeline_run`)**: Runs up to 32 nodes across built-in and upstream tools in a single turn with Kahn's cycle-check pre-flight, typed `${steps.<id>.<path>}` / `${vars.<name>}` interpolation, safe `when` guards (`<ref>`, `!<ref>`, `exists(<ref>)`, `==`, `!=`), `on_error` (`fail` | `continue`), bounded parallel worker pool (`max_concurrency` `1..8`, serializing nodes sharing a DBGp `session_id`), `return_nodes` + `select` field projection, `save_artifacts`, and named `"pipelines"` presets in `oracles.json`.

### Aggregating Other MCP Servers (Upstreams)

`ahk-mcp.exe` can also act as an **MCP aggregator**: it connects to any number of third-party MCP servers and re-exposes their tools as `<prefix>__<tool>` (prefix defaults to the upstream name), forwarding `tools/call` verbatim (`content`, `structuredContent`, `isError` untouched).

- **Transports**: stdio (`command` + `args`, or `commandLine`; `.cmd`/`.bat` such as `npx` are wrapped with `cmd.exe`), **Streamable HTTP** (`url` + `headers`, JSON and SSE replies, `Mcp-Session-Id`), and newline JSON-RPC over **TCP** (`tcp` + optional `token` handshake, e.g. Rust `ahk --serve`). Legacy HTTP+SSE is rejected.
- **Config**: an `upstreams` object in `oracles.json` (the standard `mcpServers` block is accepted as an alias, so existing host configs can be pasted), `--upstream`, or live via `upstream_config` (`list`, `add`, `remove`, `restart`, `refresh`, `save`). Optional per-upstream `prefix`, `exposure` (`direct` | `deferred`), `include`, `exclude`, `timeoutMs` (default 120000), `startupTimeoutMs` (default 20000), `disabled`.
- **Behaviour**: upstreams start in parallel at boot (`tools/list` waits up to 25 s for them); each stdio upstream runs in its own `KILL_ON_JOB_CLOSE` Job Object with a captured stderr tail; a crashed upstream auto-restarts on the next call; per-call timeouts send `notifications/cancelled`; upstream `notifications/tools/list_changed` is propagated to the host (`capabilities.tools.listChanged: true`). `upstream_call` invokes any upstream tool by its original name for hosts that cache `tools/list`.
- **Recursion guard**: child processes inherit `AHK_MCP_HUB_DEPTH+1`; upstreams are disabled at depth ≥ 2, so a hub can aggregate another hub but never loop.

```json
{
  "upstreams": {
    "fs":     { "command": "npx", "args": ["-y", "@modelcontextprotocol/server-filesystem", "C:\\work"] },
    "remote": { "url": "https://mcp.example.com/mcp", "headers": { "Authorization": "Bearer <token>" }, "exclude": ["delete_all"] },
    "ahkrs":  { "tcp": "127.0.0.1:7739", "token": "<AHK_MCP_TOKEN>" }
  }
}
```

### Exposed MCP Tools (46 built-in + upstream tools)

| Category | Tools |
|---|---|
| Routing, Config & Validation | `version`, `oracle_config`, `check`, `run` (`render_gui?`, `block_hooks?`, `key_history?`), `probe_matrix` |
| Context RAG, Artifacts & DAG | `tool_search`, `tool_call`, `artifact_query`, `pipeline_run` |
| Upstream MCP Aggregation | `upstream_config`, `upstream_call`, plus every aggregated `<prefix>__<tool>` |
| DBGp Debug Control | `debug_launch` (`suppress_dialogs?`, `render_gui?`, `block_hooks?`), `debug_attach`, `debug_detach`, `debug_terminate`, `debug_sessions`, `debug_continue`, `debug_pause`, `debug_step` |
| Breakpoints & Stack | `breakpoint_set` (line, exception, `condition`, `hit_condition`/`hit_value`, `log_message`), `breakpoint_list`, `breakpoint_remove`, `breakpoint_update`, `stack_get`, `vars_get`, `var_set` |
| Flight Recorder & Profiler | `trace_control` (`win32_categories`: `file|window|registry|dll|process|com`, `trace_calls`), `trace_read`, `profile_get` (`hotspots` + `callHotspots`) |
| KeyHistory, Hotkeys & Hooks | `key_history` (`read`, `clear`, `hotkeys`, `hooks`, `toggle_hooks`, `reclaim_hooks`, `inject`, `conflicts`) |
| Runtime Inspection, Memory & Eval | `symbols_list`, `runtime_inspect` (`aspect`: `hotkeys`\|`key_history`\|`all`), `gui_render`, `modules_list`, `memory_read`, `eval`, `call` |
| Hardware Watchpoints & Diff | `watchpoint_set`, `watchpoint_remove`, `diff_trace`, `rust_ahk_surface` |
| Optional GhydraMCP Bridge | `ghydra_status`, `ghydra_decompile`, `ghydra_xrefs`, `ghydra_sync_crash`, `ghydra_discover_profile` |

## System Verification
- Run: `python -I test\run.py`

Test suites:
- `test/test_protocol.py` — MCP JSON-RPC 2.0 protocol, oracle routing, checksum verification, non-redistribution check, large payloads, `A_Args`, ambiguity detection
- `test/test_desktop_isolation.py` — Isolated desktop suppression, warnings/errors/throws, Job Object hang kill, fault codes, zero desktop leaks
- `test/test_debugger.py` — Interactive DBGp launch/step/breakpoints/vars/stack/pause across x64/x86 dialects, `symbols_list`, `runtime_inspect`, `eval`, `call`, live `debug_attach`/`debug_detach`, safepoint concurrency
- `test/test_tracer_profiler.py` — 100k-loop tracing & QPC profiler hotspots, live session trace, conditional/logpoint/hit-count breakpoints, full `v1` preparse validation
- `test/test_corpus_parity.py` — Side-by-side verdict + error line parity against `ahk-headless` across stratified corpus scripts
- `test/test_advanced.py` — Real native `0xC0000005` VEH crash telemetry, `h-v2` safe check telemetry, `DR0` hardware watchpoints, Win32 IAT boundary tracing, `diff_trace`
- `test/test_ghydra.py` — Offline GhydraMCP degradation and mock HATEOAS REST verification (rebasing, decompile, xrefs, crash comment sync, profile discovery)
- `test/test_insights.py` — Enter+Exit Win32/COM/`DllCall` tracing, `call_enter`/`call_leave` & inclusive `callHotspots`, `memory_read`/`modules_list`, Rust `ahk` MCP bridge (`rust_ahk_surface`, `trace: true` + `profile`, line-by-line `diff_trace`, native DBGp `debug_launch`), `AHK_REFERENCE_MCP` peer delegation, and batch `probe_matrix`
- `test/test_oracle_config.py` — User oracle path & SHA-256 hash override precedence (`--config`, `AHK_MCP_CONFIG`, `--oracle`, `--hash`, `AHK_MCP_ORACLE_*`, `AHK_MCP_HASH_*`), live `oracle_config` (`set`, `adopt_current_hash`, `save`, `clear`, `reload`), and `tools/probe_profile.py --set-hash`
- `test/test_upstream.py` — Upstream MCP aggregation against `test/mock_mcp_server.py` over stdio, TCP, and Streamable HTTP (JSON + SSE, session id, auth header): verbatim passthrough, sanitized names, timeouts + cancellation, `tools/list_changed`, crash auto-restart with stderr tail, include/exclude, config persistence + `mcpServers` alias, hub-in-hub, and recursion guard
- `test/test_tool_rag.py` — Progressive Tool Discovery (`--tool-profile full|compact`, `AHK_MCP_TOOL_PROFILE`), per-upstream `exposure` (`direct`|`deferred`), BM25 + wildcard `tool_search`, dynamic re-indexing on `upstream_config`, `tool_call` dispatch, offline `embedUrl` fallback, and hybrid semantic rerank against mock `/v1/embeddings`
- `test/test_artifacts.py` — Ephemeral RAM `ArtifactStore` spilling (`--max-inline-bytes`, `compact` default 12 KiB), `artifact_query` (`list`, `stats`, `path`, `slice`, `search` BM25 + regex), `inline: true` bypass, LRU `maxTotalBytes` eviction, and cross-process `--artifacts-dir` persistence
- `test/test_dag.py` — Declarative `pipeline_run` pre-flight cycle/ref/recursion validation with zero side effects, typed object interpolation (`run` crashReport -> `ghydra_sync_crash`), `when` conditionals, `on_error` (`fail`|`continue`), parallel speedup across independent upstreams, per-`session_id` DBGp serialization, `return_nodes` + `select` projection, `save_artifacts`, and config `pipelines` presets
- `test/test_security_3lite.py` — Gate 13: Security 3-Lite elastic RAM policy (`auto`, `50%`, `4G`, `unlimited`), `--lock-config` mutation blocking, secret environment variable sanitization (`v2.1` + `rust-v2.1`), `--rust-ahk-sha256` pinning, `--low-integrity` desktop containment, and `--token-file` + Rust `--serve` token scrubbing
- `test/test_headless_gui.py` — Gate 14: Memory-only GUI & zero-popup debugging across vanilla `v2.1` and Rust `rust-v2.1` (`suppress_dialogs=true` + `render_gui=false` decoupled from `headless`), `gui_render` (`list`, `inspect` child controls in memory, `show`, `hide`, `configure`), throw/error popup suppression, and `compact` `tool_search` discovery
- `test/test_fetch_oracles.py` — Gate 15: GitHub release downloader & organizer (`v1`, `v2`, `v2.1`, `h-v1`, `h-v2`), Zip-Slip guard, custom directory/binary mapping (`use` + arch validation), installer path suggestions (`suggest`), non-destructive `oracles.json` updates, and `AHK_MCP_ORACLES_DIR` auto-discovery
- `test/test_key_history.py` — Gate 16: `key_history` primary debugger tool (`read`, `hotkeys`, `hooks`, `toggle_hooks` across live & DBGp-paused safepoints, `reclaim_hooks`, deterministic `WM_HOTKEY`/`KBDLLHOOKSTRUCT` `inject`, static + cross-script `conflicts`), `block_hooks` virtualization, `run(..., key_history=true)`, `runtime_inspect` hotkey/history integration, `compact` profile core exposure, and `tools/ahk/KeyManager.ahk` verification on vanilla `v2.1` and `rust-v2.1`
