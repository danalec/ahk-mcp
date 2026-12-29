# Configuration, CLI Flags, MCP Aggregation & Tools Reference

← [Back to README](../README.md) · Related: [Setup by OS](./setup-by-os.md) · [Security 3-Lite](./security-3-lite.md) · [Context & DAG Design](./context-and-dag-design.md) · [Token Reduction Architecture](./token-reduction-architecture.md)

## MCP Usage & Custom Oracle/Hash Configuration

```powershell
.\bin\ahk-mcp.exe
```

Copy [`oracles.example.json`](../oracles.example.json) to `oracles.json` (gitignored, auto-loaded at startup) or pass explicit flags/environment variables (precedence: live `oracle_config` > CLI `--oracle`/`--hash` > env `AHK_MCP_ORACLE_*`/`AHK_MCP_HASH_*` > `--config`/`AHK_MCP_CONFIG`/`oracles.json` > auto-discovery):

- `--config <path>` or `AHK_MCP_CONFIG=<path>` (defaults to `<repo>\oracles.json` if present)
- `--oracle <name>=<path>` (repeatable) or `AHK_MCP_ORACLE_<NAME>=<path>` (`V1`, `V1_X86`, `V2`, `V2_X86`, `V21`, `V21_X86`, `HV1`, `HV1_X86`, `HV2`, `HV2_X86`)
- `--hash <name>=<sha256>` (repeatable) or `AHK_MCP_HASH_<NAME>=<sha256>`
- `--profiles-dir <dir>`
- `--ghydra-url http://127.0.0.1:8192` or `GHYDRA_MCP_URL` — connects to **[TeskesLab/GhydraMCP](https://github.com/TeskesLab/GhydraMCP/)** (recommended GhydraMCP server; auto-probes `127.0.0.1:8192..8207` when unset)
- `--rust-ahk <exe>` or `AHK_MCP_RUST_AHK` (auto-discovers `..\ahk\target\release\ahk.exe`), plus `--rust-ahk-tcp <host:port>` / `--rust-ahk-token <tok>` / `--token-file <path>` (`AHK_MCP_RUST_TCP` / `AHK_MCP_TOKEN` / `AHK_MCP_TOKEN_FILE`)
- **Security 3-Lite flags / env / `"security"` config block** (see [security-3-lite.md](./security-3-lite.md)):
  - `--mem-limit <spec>` / `AHK_MCP_MEM_LIMIT` / `security.memoryLimit` (default `"auto"`: 70% available physical RAM capped at avail − 4 GiB OS headroom and clamped between 2 GiB floor and 80% total RAM; also `<N>%`, `<N>[K|M|G]`, `"unlimited"`)
  - `--max-procs <N>` / `AHK_MCP_MAX_PROCS` / `security.activeProcessLimit` (default `32`), `--no-ui-restrictions` / `AHK_MCP_UI_RESTRICTIONS`
  - `--lock-config` / `AHK_MCP_LOCK_CONFIG` / `security.lockConfig` (blocks `oracle_config` mutations and `upstream_config` add/remove/save, allowing only `get`/`list`)
  - `--low-integrity` / `AHK_MCP_LOW_INTEGRITY` / `security.lowIntegrity` (spawns target workers with Low Mandatory Integrity `S-1-16-4096` on `S:(ML;;;;;LW)` desktops)
  - `--no-sanitize-env` / `AHK_MCP_SANITIZE_ENV` / `security.sanitizeEnv` (default `true`: strips `*TOKEN*`, `*SECRET*`, `*API_KEY*`, credentials from spawned targets)
  - `--rust-ahk-sha256 <hex>` / `AHK_MCP_RUST_AHK_SHA256` / `security.rustAhkSha256` and `--no-rust-desktop-isolation` / `security.isolateRustDesktop`
- **Live runtime updates (`oracle_config`)**: inspect, set, swap hashes (`sha256` or `adopt_current_hash: true`), clear back to defaults, reload `profiles/*.json`, or persist changes to `oracles.json` without restarting `ahk-mcp.exe`.
- `--upstream <name>=<command line | http(s)://url | tcp://host:port | {json spec}>` (repeatable) — aggregate a third-party MCP server (see below).
- `--tool-profile <full|compact>` or `AHK_MCP_TOOL_PROFILE` (or `"toolProfile"` in `oracles.json`; defaults to `full`): `compact` limits `tools/list` to 9 core tools (`version`, `check`, `run`, `oracle_config`, `key_history`, `tool_search`, `tool_call`, `artifact_query`, `pipeline_run`) while keeping all 73 built-ins and `"exposure": "deferred"` upstream tools searchable via `tool_search` and callable via `tool_call` / `pipeline_run`.
- `--max-inline-bytes <bytes>` or `AHK_MCP_MAX_INLINE_BYTES` (defaults to `12288` in `compact` profile, `0`/disabled in `full` unless configured via `"artifacts": { "maxInlineBytes": ... }`), `--max-artifact-bytes <bytes>` (default 64 MiB LRU RAM cap), and `--artifacts-dir <dir>` / `AHK_MCP_ARTIFACTS_DIR` (optional disk persistence for cross-process `artifactId` sharing). Pass `"inline": true` on any `tools/call` to bypass spilling.
- **Interactive Debugger, Live Inspector UI & DAP flags** (see [interactive-debugger.md](./interactive-debugger.md)):
  - `--dap` (standalone stdio Debug Adapter Protocol) or `--dap-tcp <host:port>` (loopback TCP DAP, default `127.0.0.1:4711`)
  - `--ui <host:port>` (embedded loopback HTTP/SSE Live Inspector, default `127.0.0.1:7331`)
  - `--http-mcp <host:port>` or `AHK_MCP_HTTP_MCP` (Streamable HTTP MCP transport, default `127.0.0.1:7740`; see below)
  - `--co-debug` (starts both `--dap-tcp` and `--ui` alongside MCP stdio, advertising `%LOCALAPPDATA%\ahk-mcp\live-hub.json`)
  - `--standalone` / `--serve` (keeps `--ui` / `--dap-tcp` running cleanly without stdin until `Ctrl+C`)
  - `--open` (opens the Live Inspector in the default browser) and `--theme <id>` (pre-selects one of the 14 monitor themes, e.g. `eva`, `synthwave`, `silver`)

## Context-Efficient Tool RAG, Artifact Store & Declarative DAG

- **Tool RAG (`tool_search` + `tool_call`)**: Built-in `< 1 ms` BM25 index splitting `snake_case`, `camelCase`, dots, and `__` prefixes with domain tag enrichment and wildcard matching (`ghydra_*`), plus optional WinHTTP rerank against an OpenAI-compatible `/v1/embeddings` endpoint (`"rag": { "embedUrl", "embedModel", "mode", "topK" }` in `oracles.json`, falling back silently to BM25 if offline).
- **Ephemeral Artifact Store (`artifact_query`)**: Automatically spills oversized tool/upstream replies above `maxInlineBytes` into an LRU-bounded RAM store (`art-0001`, ...), returning a compact envelope (`artifactId`, `totalBytes`, `stats`, `summary`). Query stored artifacts via `mode`: `stats`, `slice` (`path?`, `offset`, `limit`), `path` (dot/bracket/slice selectors e.g. `trace.events[0..5]`), `search` (BM25 or `regex: true`), or `list: true`.
- **Declarative DAG (`pipeline_run`)**: Runs up to 32 nodes across built-in and upstream tools in a single turn with Kahn's cycle-check pre-flight, typed `${steps.<id>.<path>}` / `${vars.<name>}` interpolation, safe `when` guards (`<ref>`, `!<ref>`, `exists(<ref>)`, `==`, `!=`), `on_error` (`fail` | `continue`), bounded parallel worker pool (`max_concurrency` `1..8`, serializing nodes sharing a DBGp `session_id`), `return_nodes` + `select` field projection, `save_artifacts`, and named `"pipelines"` presets in `oracles.json`.

## Streamable HTTP MCP Transport

`--http-mcp [host:port]` (or `AHK_MCP_HTTP_MCP`) serves the MCP protocol over HTTP alongside stdio, reusing the same registry/task manager without modifying the stdio loop. Defaults to loopback `127.0.0.1:7740` (port `0` = ephemeral); a non-loopback host is an explicit opt-in. On start it prints the URL and a random bearer token to stderr.

- `POST /mcp` — JSON-RPC request/response (`initialize`, `ping`, `tools/list`, `tools/call` incl. task augmentation + `structuredContent`, `prompts/*`, `completion/complete`, `resources/*`, `tasks/*`). Authenticate with `x-ahk-token: <token>`, `Authorization: Bearer <token>`, or `?token=<token>`; missing/invalid token → `401`. `initialize` returns an `Mcp-Session-Id` header.
- `DELETE /mcp` — close the session (`200`).
- `GET /metrics` — Prometheus text-format metrics (`ahk_mcp_tool_calls_total`, `ahk_mcp_tool_failures_total`, `ahk_mcp_tool_duration_ms_total`, per-tool labels) from the usage counters; no token required (loopback scrape).
- `GET /mcp` — `405` in v1: server-initiated SSE push is not implemented; clients poll `tasks/get` for async results. Elicitation is stdio-only in v1 (HTTP destructive calls proceed without the prompt; loopback + token mitigate).

## Aggregating Other MCP Servers (Upstreams)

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

## Optional GhydraMCP Integration

The recommended GhydraMCP server for `ahk-mcp`'s Ghidra reverse-engineering tools (`ghydra_status`, `ghydra_decompile`, `ghydra_xrefs`, `ghydra_sync_crash`, and `ghydra_discover_profile`) is **[TeskesLab/GhydraMCP](https://github.com/TeskesLab/GhydraMCP/)**.

- When Ghidra is running with the `GhydraMCP` extension active on its default loopback port range, `ahk-mcp.exe` automatically discovers it on `127.0.0.1:8192..8207`.
- To target a specific instance or non-default port, pass `--ghydra-url http://127.0.0.1:<port>` or set `GHYDRA_MCP_URL`.

## Exposed MCP Tools (73 built-in + upstream tools)

When `--tool-profile compact` is active, `tools/list` exposes the **9 core tools**: `version`, `check`, `run`, `oracle_config`, `key_history`, `tool_search`, `tool_call`, `artifact_query`, and `pipeline_run`. All 73 built-ins remain discoverable via `tool_search` and callable via `tool_call` or `pipeline_run`.

| Category | Tools |
|---|---|
| Routing, Config & Validation | `version`, `oracle_config`, `check`, `run` (`render_gui?`, `block_hooks?`, `key_history?`), `probe_matrix` |
| Context RAG, Artifacts & DAG | `tool_search`, `tool_call`, `artifact_query`, `pipeline_run` |
| Upstream MCP Aggregation | `upstream_config`, `upstream_call`, plus every aggregated `<prefix>__<tool>` |
| DBGp Debug Control & Live UI | `debug_launch` (`suppress_dialogs?`, `render_gui?`, `block_hooks?`), `debug_attach`, `debug_detach`, `debug_terminate`, `debug_sessions`, `debug_processes`, `debug_ui`, `debug_continue`, `debug_pause`, `debug_step` |
| Breakpoints & Stack | `breakpoint_set` (line, exception, `condition`, `hit_condition`/`hit_value`, `log_message`), `breakpoint_list`, `breakpoint_remove`, `breakpoint_update`, `stack_get`, `vars_get`, `var_set` |
| Flight Recorder, Time-Travel & Profiler | `trace_control` (`win32_categories`: `file|window|registry|dll|process|com`, `trace_calls`), `trace_read`, `profile_get` (`hotspots` + `callHotspots`), `timeline_read`, `trace_export` (`html` \| `speedscope`) |
| KeyHistory, Hotkeys & Hooks | `key_history` (`read`, `clear`, `hotkeys`, `hooks`, `toggle_hooks`, `reclaim_hooks`, `dispatch`, `conflicts`) |
| Runtime Inspection, Memory & Eval | `symbols_list`, `runtime_inspect` (`aspect`: `hotkeys`\|`key_history`\|`all`), `gui_render`, `modules_list`, `memory_read`, `eval`, `call`, `autoitx` (`func`+`args`; omit `func` to list AU3_* exports) |
| Hardware Watchpoints & Diff | `watchpoint_set`, `watchpoint_remove`, `diff_trace`, `rust_ahk_surface` |
| Optional [GhydraMCP](https://github.com/TeskesLab/GhydraMCP/) Bridge | `ghydra_status`, `ghydra_decompile`, `ghydra_xrefs`, `ghydra_sync_crash`, `ghydra_discover_profile` |
| Read-Only UIA Inspection | `uia_windows`, `uia_tree`, `uia_find`, `uia_element`, `uia_under_cursor`, `uia_highlight` |
| Source Navigation (clean-room LSP) | `navigate` (`symbols`\|`definition`\|`references`\|`hover`\|`workspace_symbols`\|`rename`) |
| Documentation Search | `doc_search` (BM25 over a runtime-fetched corpus) |
| Library Catalog | `library_list`, `library_info`, `library_search`, `library_import` |
| Tool Settings & Ops | `tool_settings`, `analytics` |
| File Tools & Editor | `file_view`, `file_list`, `file_create`, `file_edit`, `active_file`, `vscode_open`, `vscode_problems` |
| Watch Validation | `watch_validate` |

### Read-Only UIA Inspection (`uia_*`)

Native Win32 COM UI Automation client in the hub — no AHK dependency, dialect-independent. Strictly read-only: reads properties and pattern availability/live state, never invokes a control pattern or sends input. `uia_highlight` draws only our own click-through, auto-expiring overlay.

Durable `@path` selectors survive app restarts (property chains, not RuntimeIds):

```
Window/Pane/Button"Save"        # Name discriminator
Window/Pane/Button#SaveBtn      # AutomationId
Window/Pane/Button$NativeButton # ClassName
Window/Pane/Button"Save":2      # 2nd occurrence
```

`/ : " # $ %` inside values are percent-encoded. Workflow: `uia_windows → uia_tree → uia_find/uia_element → uia_highlight`. Walks are bounded (depth/node caps, hard timeout) so a hung target cannot stall the stdio loop. Empty/minimized/cloaked/elevated windows are reported with a hint rather than as a bug.

### Source Navigation (`navigate`)

Clean-room LSP client written from the LSP specification. The THQBY AutoHotkey v2 language server (LGPL-3.0) is spawned as a **separate process** — the same arm's-length pattern as the GPL AutoHotkey oracles. It is never bundled or committed: it is user-installed (auto-discovered in the VS Code extensions dirs) or runtime-fetched into gitignored `oracles/lsp/`. No server source is read or copied.

Actions: `symbols`, `definition`, `references`, `hover`, `workspace_symbols`, `rename` (preview by default; `apply:true` writes the WorkspaceEdit through the path policy). Positions are 1-based. `engine`: `auto` (default), `lsp` (require server), `text` (force the approximate text-search fallback, marked `approximate: true`). Without a server/node, navigation falls back to approximate text search automatically. `debug_raw: true` includes the raw LSP result for diagnostics. `server_path`/`node_path` override auto-discovery.

### Documentation Search (`doc_search`)

BM25 search (reusing the tool-RAG tokenizer) over an AutoHotkey documentation corpus loaded **at runtime** from `oracles/docs/ahk_docs.json` (or `AHK_MCP_DOCS_FILE`, or a per-call `corpus` path). The corpus is **never bundled** — AHK documentation is GPL-derived and this repo is AGPL-3.0-only with zero bundled AHK content. Fetch it with `python tools/fetch_docs.py` (downloads the MIT-licensed TrueCrime consolidated JSON and converts it; `--from-local <json>` works offline). When absent, `doc_search` returns an actionable fetch hint. Args: `query` (required), `kind` (`Function`/`Variable`/`Class`/`Method`/...), `limit`, `corpus`. Read-only views are exposed as `ahk://docs/{functions,variables,classes,methods}` resources.

### Library Catalog (`library_*`)

Scans `.ahk` libraries in configured directories (`dirs` arg, else `AHK_MCP_LIB_DIRS` `;`-separated, else default `Lib` dirs) and extracts functions, classes, methods, hotkeys, labels and `#Include` dependencies.

**Scope-aware mode:** when the sibling Rust `ahk` is configured (`--rust-ahk`), the catalog uses its `symbols` tool, which walks the real parser AST — so symbols carry correct `container`/`scope` (global vs nested functions), `kind` (Method vs Function), and `static` flags, and strings/comments never yield symbols. `library_info` reports `scopeAware: true` in this mode. Without the Rust bridge it falls back to a heuristic line parse (`scopeAware: false`).

- `library_list` — libraries with symbol counts, classes and includes; `query`/`category` filters.
- `library_info` — full symbol list for one library (`name` or `path`).
- `library_search` — fuzzy symbol search across libraries (exact match ranked above substring).
- `library_import` — copy a library into `target_dir` with a provenance/attribution header. **Preview by default** (`applied:false`); `apply:true` writes and refuses silent overwrite unless `overwrite:true`.

### Tool Settings & Ops (`tool_settings`, `analytics`)

- `tool_settings` — per-tool `disable`/`enable` and name `alias`/`unalias` (also `reset`, `get`). Disabled tools are hidden from `tools/list` and rejected by `tools/call`; aliases resolve at call time. Also configurable via `AHK_MCP_DISABLED_TOOLS` (comma-separated) and `AHK_MCP_TOOL_ALIASES` (JSON object).
- `analytics` — per-tool call/success/fail counts and average duration (`summary`, `reset`). Every call also appends to a rotating debug journal at `logs/ahk-mcp.log` (512 KB cap, one backup).
- **MCP Apps**: `ui://ahk/inspector` is served as `text/html;profile=mcp-app` (the `io.modelcontextprotocol/ui` surface) via `resources/read`.

### File Tools & Editor (`file_*`, `active_file`, `vscode_*`)

File access is restricted to **allowed roots**: the working directory plus `AHK_MCP_ALLOWED_DIRS` (`;`-separated). Paths are resolved to absolute, **symlink-resolved** real paths before the allowlist check, so a symlink escaping the roots is refused.

- `file_view` / `file_list` — read a file / list a directory (allowlisted).
- `file_create` — create a file; refuses silent overwrite unless `overwrite:true`.
- `file_edit` — exact string replacement; rejects ambiguous matches unless `replace_all:true`, and errors when `old_string` is absent.
- `active_file` — get/set the active editor file (allowlisted) other tools can default to.
- `vscode_open` — open a file in VS Code (`code` on PATH); `vscode_problems` — return validation diagnostics via the check engines.

`file_create` and `file_edit` are treated as destructive and pass through the elicitation gate when the client supports it.

### Watch Validation (`watch_validate`)

`start` watches an allowlisted file (mtime polling, ~500 ms) and re-runs `check` on change; `status` returns the latest check result per watched file; `stop` ends the watch. Watchers run on background threads and are joined on shutdown.

## MCP Protocol Extensions

The stdio server implements the MCP protocol surface beyond `tools/*`:

- **Version negotiation**: `initialize` echoes the client's requested revision when supported (`2025-03-26`, `2025-06-18`, `2025-11-25`), otherwise answers `2025-11-25`. Declared capabilities: `tools.listChanged`, `resources` (`subscribe`, `listChanged`), `prompts.listChanged`, `completions`, and `tasks` (`list`, `cancel`, `requests.tools.call`).
- **Tool metadata**: every tool carries `title`, derived `annotations` (`readOnlyHint`/`destructiveHint`/`idempotentHint`/`openWorldHint`), and `execution.taskSupport` (`optional` for long ops, `forbidden` otherwise). Structured tools (`check`, `debug_sessions`, `navigate`, `uia_*`) declare an `outputSchema` (field/type declarations, not strict validation) and return `structuredContent` alongside the text content (suppressed when the result is spilled to an artifact).
- **Prompts**: `prompts/list` + `prompts/get` expose AHK workflow prompts (`debug-script`, `audit-hotkeys`, `parity-check`, `write-uia-selector`, `explain-trace`) with argument interpolation.
- **Resources**: `resources/list`, `resources/templates/list`, `resources/read`, `resources/subscribe`/`unsubscribe`. Read-only views delegate to existing tools (`ahk://system/info`, `ahk://oracles`, `ahk://sessions`, `ahk://tools`, `ahk://session/{id}/timeline`) plus static AHK v2 script templates (`ahk://templates/*`). A poller emits `notifications/resources/updated` when a subscribed resource's content hash changes.
- **Completion**: `completion/complete` completes tool names, oracle/interpreter names, session ids, resource URIs, and prompt names.
- **Elicitation**: destructive operations (`var_set`, `key_history` dispatch/toggle/reclaim) trigger an `elicitation/create` round trip **only** when the client declared the `elicitation` capability and `--lock-config` is not set; decline/cancel aborts the call. Clients without the capability are unaffected. During the round trip the server answers `ping` but ignores other client traffic for up to 60 s (the call blocks).
- **Tasks (2025-11-25)**: a `tools/call` carrying a `task` field on a task-capable tool returns a `CreateTaskResult` immediately; the tool runs on a background worker. Poll with `tasks/get`, list with `tasks/list`, cancel with `tasks/cancel`, and retrieve the final `CallToolResult` (with `io.modelcontextprotocol/related-task` `_meta`) via `tasks/result`. `notifications/tasks/status` is emitted on status changes. Task-augmenting a `forbidden` tool returns `-32601`; cancelling a terminal task returns `-32602`. `tasks/result` blocks until terminal, bounded by the task TTL + 30 s (default cap 10 min). This is a local single-user stdio server: tasks are not bound to an authenticated requestor, so `tasks/list` exposes task metadata to any caller that can reach the server; task IDs are high-entropy to resist guessing.
