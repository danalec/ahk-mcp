# TrueCrime Feature Parity — Inventory, Comparison & Gap Plan

Status: **plan only** (no implementation in this change).
Date: 2026-12-15.

Comparison baseline:

| Tree | Path | Revision | Stack | License |
|---|---|---|---|---|
| TrueCrime `ahk-mcp` | `C:/Users/danalec/Documents/src/ahk-project/ahk-mcpTrueCrime` | `ec8ce41` (master, clean) | TypeScript / Node 20+ | MIT |
| Our `ahk-mcp` | this worktree `feat/auto-20261215-f6f08882` | `adebe5b` (v2.0.2, == `forgejo/main`) | C++ hub + agent DLL, Rust monitor | Apache-2.0 |

Method: every claim below was verified against source (registry counts, handler
registrations, grep absence checks), not against READMEs. The worktree shows
only file-mode/EOL noise in `git diff` (0 insertions/deletions); no in-flight
content edits were present at comparison time.

Product framing that shapes the plan:

- **TrueCrime is a development-time server for AutoHotkey v2 only**: check,
  navigate, edit, run, docs, libraries, UIA inspection.
- **Ours is a runtime debugger / flight recorder / low-token aggregator** for
  unmodified v1.1, v2.0, v2.1-alpha and AutoHotkey_H, plus the sibling Rust
  `ahk`. Most TrueCrime gaps are *scope* gaps, not defects. The plan therefore
  distinguishes "build natively" from "aggregate as upstream" (we already ship
  upstream MCP aggregation) and from "deliberately skip".

---

## 1. TrueCrime feature inventory (source-verified)

### 1.1 Tool surface

`src/core/tool-registry.ts` registers **55 handlers**. `src/core/tool-metadata.ts`
advertises **45** of them through 6 toolsets (`src/core/toolsets.ts`); only
`core` is listed by default, switchable via `AHK_MCP_TOOLSETS` or `AHK_Settings`
(`enable_toolset` / `disable_toolset` / `reset_toolsets`) with
`notifications/tools/list_changed`.

| Toolset | Tools (count) | Notes |
|---|---|---|
| `core` (12) | `AHK_Check`, `AHK_Navigate`, `AHK_File_View`, `AHK_File_List`, `AHK_File_Active`, `AHK_File_Edit`, `AHK_File_Create`, `AHK_Run`, `AHK_Doc_Search`, `AHK_Eval`, `AHK_Config`, `AHK_Settings` | `AHK_Settings` always listed |
| `debug` (3) | `AHK_Debug_DBGp`, `AHK_Debug_Agent`, `AHK_Cloud_Validate` | "Cloud" validate actually spawns the interpreter **locally**; supports `watch` mode (auto-validate on save) — `src/tools/ahk-cloud-validate.ts:1-6` |
| `library` (4) | `AHK_Library_List`, `AHK_Library_Info`, `AHK_Library_Import`, `AHK_Library_Search` | scanner + metadata extractor + dependency resolver (`src/core/library-catalog.ts`, `library-scanner.ts`, `metadata-extractor.ts`, `dependency-resolver.ts`) |
| `uia` (6) | `uia_windows`, `uia_tree`, `uia_find`, `uia_element`, `uia_under_cursor`, `uia_highlight` | strictly read-only; headless AHK inspector (`inspector/uia_daemon.ahk` & siblings); `docs/UIA_INSPECTION.md` |
| `extras` (4) | `AHK_VSCode_Open`, `AHK_VSCode_Problems`, `AHK_Analytics`, `AHK_Tools_Search` | |
| `legacy` (16) | `AHK_Diagnostics`, `AHK_Analyze`, `AHK_LSP`, `AHK_Lint`, `AHK_THQBY_Document_Symbols`, `AHK_Workflow_Analyze_Fix_Run`, `AHK_File_Edit_Small`, `AHK_File_Edit_Advanced`, `AHK_File_Recent`, `AHK_File_Detect`, `AHK_Context_Loader`, `AHK_Process_Request`, `AHK_Smart_Orchestrator`, `AHK_Summary`, `AHK_Prompts`, `AHK_Repl_Reset` | superseded, kept for old prompts |

Registered but **hidden** (not advertised/callable via `tools/list`,
`tool-metadata.ts:275-276`): `AHK_File_Edit_Diff`, `AHK_Sampling_Enhancer`
(MCP-sampling context enrichment), `AHK_Active_File` (alias), `AHK_Alpha`
(script alpha-version management), `AHK_Test_Interactive` (manual-verification
PASS/FAIL checklist), `AHK_Trace_Viewer` (distributed-trace query). Also
registered outside the metadata table: `AHK_Cache_Stats`, `ahk-parse-ast`
(AST dump), and `search`/`fetch` (ChatGPT-compatible, SSE mode only).

Key tool semantics:

- `AHK_Check` — up to **three engines**: AutoHotkey `/Validate` (authoritative
  load-time errors), THQBY language server, built-in static checks; static
  errors demoted to warnings when an authoritative engine ran; text +
  `structuredContent` (`src/tools/ahk-check.ts:21-30,235` — interpreter engine
  spawns `/ErrorStdOut=utf-8 /Validate`).
- `AHK_Navigate` — `symbols`, `definition`, `references`, `hover`,
  `workspace_symbols`, `rename` (preview by default) through one long-lived
  THQBY v2 LSP process (`src/utils/thqby-lsp-client.ts`); text-search fallback
  marked `approximate` without THQBY.
- `AHK_Eval` — persistent REPL process (shared `ReplSession`, state survives
  across calls); `{ "reset": true }` restarts it; hosts `scripts/repl-host.ahk`
  (`src/tools/ahk-eval.ts:9-13`, `src/repl.ts`).
- `AHK_Run` — process tracking, window detection (`src/core/window-detect.ts`),
  `waitForStdoutLine` startup sync, native elicitation for a missing script path
  (`src/server.ts:414-420`).
- File tools — allowlisted roots (MCP client roots, `AHK_MCP_SCRIPT_DIR`,
  `AHK_Config` dirs, cwd, `AHK_MCP_ALLOWED_DIRS`), symlink-resolved checks,
  writes through symlinks refused (`src/core/path-policy.ts`,
  `path-interceptor.ts`); active-file awareness (`src/core/active-file.ts`);
  dry-run preview (`src/utils/dry-run-preview.ts`).
- `AHK_Doc_Search` — bundled v2 docs corpus (`data/ahk_documentation_full.json`
  249 KB + index 7 KB + `ahk_index.json` 6 KB + `ahk_structure.csv` 37 KB ≈
  299 KB total); matching is case-insensitive substring on name/description
  (`src/tools/ahk-docs-search.ts:223-224`) — not BM25.
- UIA family — property-chain `@path` selectors that survive app restarts;
  every element result carries a paste-ready AHK v2 snippet **executed against
  the live tree and verified to resolve back**; `uia_highlight` draws a
  click-through overlay; never obtains/invokes a control pattern
  (`docs/UIA_INSPECTION.md`).

### 1.2 MCP protocol features

| Feature | Evidence |
|---|---|
| stdio + Streamable HTTP (opt-in `--http` / `AHK_MCP_TRANSPORT=http`) + legacy SSE (`--sse`) | `src/server.ts:2090,2187-2201` (`createMcpHandler`) |
| Protocol eras: 2025 handshake revisions **and 2026-07-28** per-request `_meta` envelope | `src/server/era.ts` |
| `resources/list`, `templates/list`, `subscribe`/`unsubscribe`, `read`; `resourceUpdated` deduped by content hash | `src/server.ts:882-939`, `src/server/change-notifier.ts` |
| Resource URIs: `ahk://context/auto`, `ahk://docs/{functions,variables,classes,methods}`, `ahk://templates/{file-system-watcher,clipboard-manager,cpu-monitor,hotkey-toggle}`, `ahk://system/clipboard` (live), `ahk://system/info`, `mcp://server-card.json`, `ui://ahk/analytics-dashboard` | `src/server.ts:780-854` |
| `prompts/list` + `prompts/get` (prompt catalog) | `src/server.ts:633-663` |
| `completion/complete` | `src/server.ts:1467` |
| Native elicitation (`server.elicitInput`) + `InputRequiredResult`; legacy `_meta.elicitation` confirm/choice/input for destructive ops | `src/server.ts:414-420`, `src/core/elicitation.ts` |
| Async **tasks**: `tasks/get`, `tasks/cancel`; 13 task-capable tools (`execution.taskSupport`); per-principal concurrency + timeout caps | `src/server.ts:561-578`, `src/core/task-manager.ts`, `tool-metadata.ts:61-75` |
| `structuredContent` + `outputSchema` on tools | `docs/UIA_INSPECTION.md:27-42`, tool definitions |
| Derived annotations (`readOnlyHint`/`destructiveHint`/`idempotentHint`/`openWorldHint`), human titles, inline SVG `icons` (2026-07-28) | `tool-metadata.ts:77-198` |
| **MCP Apps** extension (`io.modelcontextprotocol/ui`, protocol 2026-01-26): analytics dashboard served as `ui://` HTML app | `src/core/mcp-apps.ts` |
| Toolset switching + `tools/list_changed`; per-tool disable messages; parameter aliases; zod validation middleware; check-result cache | `toolsets.ts`, `tool-settings.ts`, `parameter-aliases.ts`, `validation-middleware.ts`, `check-cache.ts` |
| ChatGPT `search`/`fetch` compatibility (SSE only) | `tool-registry.ts:148-210` |

### 1.3 Subsystems beyond tools

- **Compiler/static analysis**: own lexer → parser → linter (severity +
  ranges) → semantic tokens (`src/compiler/ahk-lexer.ts`, `ahk-parser.ts`,
  `ahk-linter.ts`, `ahk-semantic-tokens.ts`, `ahk-compiler.ts`).
- **LSP**: long-lived THQBY client, fix-service, diagnostics
  (`src/utils/thqby-lsp-client.ts`, `src/lsp/fix-service.ts`, `diagnostics.ts`).
- **DAP**: TCP server, default `127.0.0.1:9001`, `Content-Length` framing,
  **one client at a time**, DBGp→DAP translator (`src/dap/dap-server.ts:1-35`,
  `dap-session.ts`, `translator.ts`).
- **UIA inspector**: headless AHK daemon scripts (`inspector/uia_daemon.ahk`,
  `uia_inspect.ahk`, `uia_props.ahk`, `uia_paths.ahk`, `uia_snippet.ahk`) +
  selector validator (`src/core/uia-selector-validator.ts`).
- **Studio**: loopback-only HTTP macro service — macro catalog,
  preview → approve → run lifecycle, `NativeApprovalGateway`, integrity checks,
  rate limiting, pinned runtimes, 5-min record lifetime
  (`src/studio/studio-service.ts`, `studio-http.ts`, mounted at
  `src/server.ts:2141-2298`).
- **Dashboard**: Express monitoring page + JSON API (sessions, per-tool
  call/success/duration stats, activity feed) in HTTP mode (`src/dashboard.ts`).
- **Observability**: tool analytics, OpenTelemetry-style tracing,
  observability server, Prometheus scrape config (`src/core/tool-analytics.ts`,
  `opentelemetry.ts`, `observability-server.ts`, `tracing.ts`,
  `monitoring/prometheus.yml`), `AHK_Trace_Viewer` (hidden).
- **Debug journal**: `logs/mcp-debug.log`, 512 KB cap with rotation
  (`src/debug-journal.ts`).
- **Orchestration**: orchestration engine/context, dependency resolver,
  `AHK_Smart_Orchestrator`, `AHK_Process_Request`,
  `AHK_Workflow_Analyze_Fix_Run` (`src/core/orchestration-*.ts`,
  `code-execution/servers/autohotkey/workflow-analyze-fix-run.ts`).
- **Security**: path allowlist + symlink guard, validation middleware,
  dry-run preview, elicitation gates on destructive tools,
  `AHK_MCP_ALLOW_REMOTE_DEBUG` opt-in for non-loopback debug forwarding.

### 1.4 Ecosystem & packaging

- **Evals**: assertion-based tool tests (`evals/mcp-jam-tests.json`, 566 lines)
  + grader (`evals/lib/grade.mjs`) + optional LLM task evals with/without the
  server (`evals/`, costs API credits).
- **Code-execution mode**: generated per-tool TypeScript wrappers + thin MCP
  client runtime so agents call tools from code without loading schemas
  (`code-execution/README.md`, `runtime/`, `servers/autohotkey/`).
- **Claude ecosystem**: portable Claude Extension packaging
  (`extension/`, manifest currently disabled), `.claude/hooks/validate-ahk.ps1`
  (post-edit `/Validate`), `.claude/commands/` (specify/plan/implement/clarify/
  analyze/constitution/tasks), `.claude/memories/`,
  `scripts/setup-claude-code.ps1` (registers server + permissions + hook).
- **Docker**: `Dockerfile`, `docker-compose.yml`.
- **CI/tooling**: GitHub Actions ci/release/security, husky + lint-staged +
  prettier + eslint, jest unit/integration/coverage/AHK-harness configs.

---

## 2. Our inventory (source-verified)

### 2.1 Tools — 50 built-ins confirmed

Counted from `MakeTool(` registrations in `src/hub/tools_schema.cpp` (the
file's header comment "45 built-in tools" is **stale**; actual = 50, matching
`docs/configuration.md`). Compact profile lists 9; all 50 stay searchable via
`tool_search` and callable via `tool_call`/`pipeline_run`.

| Category | Tools |
|---|---|
| Routing/config/validation | `version`, `oracle_config`, `check`, `run`, `probe_matrix` |
| Context RAG/artifacts/DAG | `tool_search`, `tool_call`, `artifact_query`, `pipeline_run` |
| Upstream aggregation | `upstream_config`, `upstream_call`, `<prefix>__<tool>` |
| DBGp control + Live UI | `debug_launch`, `debug_attach`, `debug_detach`, `debug_terminate`, `debug_sessions`, `debug_processes`, `debug_ui`, `debug_continue`, `debug_pause`, `debug_step` |
| Breakpoints/stack | `breakpoint_set` (line/exception/condition/hit-count/logpoint), `breakpoint_list`, `breakpoint_remove`, `breakpoint_update`, `stack_get`, `vars_get`, `var_set` |
| Flight recorder/profiler | `trace_control`, `trace_read`, `profile_get`, `timeline_read`, `trace_export` (HTML/Speedscope) |
| KeyHistory/hooks | `key_history` (read/clear/hotkeys/hooks/toggle_hooks/reclaim_hooks/dispatch/conflicts) |
| Runtime inspection/eval | `symbols_list`, `runtime_inspect`, `gui_render`, `modules_list`, `memory_read`, `eval`, `call` |
| Hardware watchpoints/diff | `watchpoint_set` (DR0–DR3), `watchpoint_remove`, `diff_trace`, `rust_ahk_surface` |
| GhydraMCP bridge | `ghydra_status`, `ghydra_decompile`, `ghydra_xrefs`, `ghydra_sync_crash`, `ghydra_discover_profile` |

`check` runs two engines: instrumented vanilla oracle load-time validation
(`OneShotRequest.is_check`, `src/hub/tools_exec.cpp:589-634,907-933`) and the
sibling Rust `ahk` parser (`rust_ahk_client.cpp:679`). No THQBY engine, no
standalone static linter.

### 2.2 Protocol surface

- stdio newline-delimited JSON-RPC only; `initialize` answers
  `protocolVersion: "2025-03-26"`, capabilities = `tools.listChanged` **only**
  (`src/hub/main.cpp:802-815`); `ping`, `tools/list`, `tools/call`.
- `notifications/tools/list_changed` emitted and propagated from upstreams
  (`main.cpp:757`, `upstream.cpp:495`).
- Built-in tools return text content; `structuredContent` is **passed through
  from upstreams only** (`tools.cpp:187-188`, `artifact_store.cpp:618-619`).
  No `outputSchema`, no annotations, no titles/icons on built-ins.
- Absence greps over `src/` (0 hits each): `uia|UIAutomation`,
  `thqby`, `\blsp\b`, `doc_search`, `prometheus|opentelemetry`,
  `file_edit|file_view`, `library_catalog`, `"repl"`, `tasks/get`,
  `elicitation`, `resources/list`, `prompts/list`, `completion/complete`.
  No `Dockerfile*` anywhere in the tree.
- HTTP/SSE exists only for the embedded Live Inspector (`web_ui.cpp`), not as
  an MCP transport; as a *client* we speak Streamable HTTP to upstreams
  (`upstream.cpp`, WinHTTP + `Mcp-Session-Id`).

### 2.3 Infrastructure

- **DBGp + native DAP** (stdio & TCP) with **multi-client co-debug**
  (MCP + DAP + Web on one session); DAP commands incl. `dataBreakpointInfo` /
  `setDataBreakpoints` (hardware DR0–DR3), `completions`, `exceptionInfo`,
  custom `ahk/listProcesses|listSessions|keyHistory|toggleHooks|guiRender|
  exportTrace` (`src/hub/dap_server.cpp:785-1585`).
- **Agent DLL**: flight recorder + QPC profiler + Win32/COM/DllCall boundary
  tracing (`tracer.cpp`), 4096-entry KeyHistory + hook virtualization +
  dispatch + conflict detection (`key_tracker.cpp`), runtime/symbol inspector
  + main-thread safepoint dispatcher (`inspector.cpp` — **not** UIA),
  `eval_bridge`, `iat_shield`, VEH crash telemetry (`veh_guard`), `trampoline`,
  `discovery`. Zero-popup dialog suppression; memory-only GUI (`gui_render`).
- **Context efficiency**: BM25 + optional semantic rerank (`tool_index.cpp`),
  RAM-spilling artifact store (`artifact_store.cpp`), declarative parallel DAG
  with typed `${steps.*}` interpolation (`dag.cpp`), upstream aggregation
  (stdio / TCP+token / Streamable HTTP; direct|deferred exposure; auto-restart;
  depth guard) (`upstream.cpp`).
- **Security 3-Lite**: elastic RAM Job limits, env sanitization, optional
  Low-Integrity desktops, `--lock-config`, `--max-frame-bytes`, desktop
  isolation (`docs/security-3-lite.md`, `main.cpp:508-545`).
- **Oracles**: pinned v1.1.37.02 / v2.0.33 / v2.1-alpha.39+40 / AHK_H v1+v2
  (x86/x64), SHA-256 verified, downloader with zip safety + smoke
  (`fetch-oracles.ps1`, `tools/fetch_oracles.py`, `profiles/*.json`).
- **Live Inspector**: loopback HTTP/SSE web UI, **14 themes** (eva default,
  obsidian, amber, nord, oled, crt, synthwave, silver, dracula, gruvbox, mocha,
  solarized, tr808, barbie — `src/hub/ui_themes.h:33-34`), time-travel HTML +
  Speedscope export.
- **Rust monitor**: floating VST-patchbay GUI, mini-rack, tray, `[UI]`
  shortcut, Win + X11 backends (`monitor/`).
- **Packaging**: WiX MSI + dark-theme setup.exe, `install.ps1`/`install.sh`,
  launcher, `ahk-mcp-ui.cmd`.
- **Tests**: 21 gates in `test/run.py` (protocol, isolation, debugger, tracer,
  corpus parity, advanced, ghydra, insights, oracle config, upstream, tool RAG,
  artifacts, DAG, security, headless GUI, fetch-oracles, key history, monitor
  cargo tests, timeline/export, DAP, web UI).

---

## 3. Comparison matrix

Verdicts: **parity** · **partial** · **missing (ours)** · **ahead (ours)**.

### 3.1 Script development

| Feature | TrueCrime | Ours | Verdict |
|---|---|---|---|
| Validation engines | `/Validate` + THQBY + static linter | vanilla load-check + Rust `ahk` | partial (2 vs 3 engines; different mix) |
| Standalone static linter / AST tool | lexer+parser+linter, `ahk-parse-ast` | none exposed | missing |
| Source navigation (def/refs/rename/hover/symbols) | `AHK_Navigate` via THQBY | runtime `symbols_list` only | missing |
| File tools (view/list/create/edit/active/recent/detect) | 8+ tools, allowlist + symlink guard | none | missing (scope) |
| Bundled docs search | ~299 KB v2 corpus, substring match | none | missing |
| Library catalog/import | 4 tools + scanner/deps | none | missing |
| REPL eval | persistent process + reset | session-bound DBGp `eval`/`call` | partial (stronger context, no standalone REPL) |
| Watch-mode validation on save | `AHK_Cloud_Validate` watch | none | missing |
| VS Code integration | open + problems | none | missing |
| Workflow orchestration | Smart_Orchestrator etc. | typed parallel DAG `pipeline_run` | parity (ours more rigorous) |
| UIA live inspection | 6 read-only tools, verified snippets | none | **missing (highest-value runtime gap)** |

### 3.2 Runtime & debugging (our home turf)

| Feature | TrueCrime | Ours | Verdict |
|---|---|---|---|
| DBGp debugging | yes | yes | parity |
| DAP | TCP only, single client | stdio + TCP + multi-client co-debug + `ahk/*` extensions | ahead |
| Breakpoints | line, conditional (`ahk-debug-dbgp.ts:46`), exception (DAP) | + hit-count, logpoints, **DR0–DR3 data breakpoints** | ahead |
| Flight recorder / profiler / time-travel / export | none | full ring trace, QPC hotspots, timeline, HTML/Speedscope | ahead |
| KeyHistory / hook virtualization / dispatch / conflicts | none | full + KeyManager.ahk | ahead |
| Zero-popup + memory-only GUI | none | yes | ahead |
| Non-invasive attach/detach | DAP "attach" only listens for a DBGp connection (`dap-session.ts:238-246`) | true attach to running processes + clean detach | ahead |
| Memory/modules/VEH crash telemetry | none | yes | ahead |
| Interpreter coverage | **v2 only** | v1.1 / v2.0 / v2.1 / H + Rust parity (`diff_trace`, `probe_matrix`) | ahead |
| Ghidra bridge / Rust interop | none | 5 ghydra tools + `rust_ahk_surface` | ahead |

### 3.3 MCP protocol

| Feature | TrueCrime | Ours | Verdict |
|---|---|---|---|
| Transports | stdio + Streamable HTTP + SSE | stdio only (UI HTTP is separate) | missing |
| Protocol revision | 2025-era + 2026-07-28 envelope | 2025-03-26 | missing (behind) |
| `resources/*` (+subscribe, 13 URIs) | yes | none | missing |
| `prompts/*` | yes | none | missing |
| `completion/complete` | yes | none | missing |
| Elicitation | native + `_meta` pattern | none | missing |
| Async tasks | 13 task-capable tools | none | missing |
| `structuredContent`/`outputSchema` on own tools | yes | upstream passthrough only | missing |
| Annotations / titles / icons | derived | none | missing |
| `tools/list_changed` | yes | yes | parity |
| Context control | toolsets (env + runtime) | compact/full profiles + BM25 RAG + artifacts | parity (ours scales better) |
| Per-tool disable / parameter aliases | yes | none | missing (minor) |
| MCP Apps (`ui://`) | analytics app | own Web UI (non-standard channel) | missing (standard), equivalent UX exists |

### 3.4 Ops & ecosystem

| Feature | TrueCrime | Ours | Verdict |
|---|---|---|---|
| Usage analytics + ops dashboard | yes | none (Live Inspector is debug-centric) | missing |
| OTel / Prometheus | yes | none | missing |
| Persistent debug journal | `logs/mcp-debug.log` | no equivalent found | missing (minor) |
| Evals | assertion JSON + LLM task evals | 21 functional gates, no LLM evals | partial |
| Code-execution wrappers | generated TS modules | RAG + DAG cover the same goal | parity of intent |
| Claude hooks / commands / DXT packaging | yes | installers only | missing |
| Docker | yes | none | missing (non-goal for a native Windows product) |
| File-path security policy | allowlist + symlink guard | Security 3-Lite (RAM/env/integrity/config) | complementary; file policy only needed if file tools land |
| Native installers / monitor GUI / themes / oracle pinning | none | MSI + setup.exe, 14-theme monitor, SHA-256 oracles | ahead |

---

## 4. Gap plan

Guiding rules:

1. **Keep the identity**: debugger + flight recorder + low-token aggregator.
   New tools enter the RAG index, never the compact 9; schemas stay lean.
2. **Aggregate before reimplementing** commodity dev-time tools — upstream
   aggregation already exists and is tested (Gate 9).
3. **Multi-dialect**: every new tool declares which of v1/v2/v2.1/H it serves
   (TrueCrime is v2-only; do not silently inherit that limit).
4. **License hygiene**: repo policy is zero bundled AutoHotkey source/binaries;
   third-party assets are fetched at runtime or attributed in NOTICE.
5. **Every feature ships with a gate + negative control** (insert the defect,
   require non-zero exit) — a checker that never failed is untested.

Effort scale (rough, one developer incl. tests): S ≤ 1 day · M ≈ 2–4 days ·
L ≈ 1–2 weeks · XL > 2 weeks.

### Decided priorities (owner, 2026-12-15)

| Tier | Items | Owner decision |
|---|---|---|
| **P1 — implement now, natively** | UIA live inspection (§2.2); THQBY source navigation (§3.1) | "priority to implement" / "high priority too" — build our own solutions, not aggregation |
| **P2 — secondary, protocol leads** | MCP protocol surface (Phase 1 + §2.3/2.4 + §4.1): resources, prompts, completion, elicitation, tasks, structuredContent/outputSchema, annotations | "secondary but high priority among the secondary" |
| **P2 — secondary** | Docs search + library catalog (§2.1, §3.3) | "secondary but can be done" |
| **P4 — very low** | File tools, active-file awareness, watch validation, REPL, VS Code integration (§3.2, §3.4, §3.5) | "not priority, move to very low" |
| **P4 — very low** | Ops/ecosystem: analytics, dashboard, OTel, journal, evals, Claude hooks/DXT, Docker, Studio (§2.5, Phase 5) | "very low too" |

Phase 0 aggregation stays available as a stopgap but is **not** the chosen path
for the P1 items. Implementation status on this branch:
- **P1 implemented and gated** — native read-only UIA inspector (6 `uia_*`
  tools, Gate 21) and clean-room `navigate` LSP client (Gate 22, proven against
  the real THQBY server + approximate fallback). Tool count 50 → 57.
- **P2 protocol surface implemented and gated** — version negotiation +
  capabilities, tool annotations/title/outputSchema/structuredContent, prompts,
  completion, resources (list/templates/read/subscribe + updated poller),
  elicitation gating of destructive ops, and async tasks (Gate 23 + Gate 24).
- **P2 docs search + library catalog implemented and gated** — `doc_search`
  (BM25 over a runtime-fetched, never-bundled corpus; `tools/fetch_docs.py`) +
  `ahk://docs/*` resources (Gate 25, incl. live proof vs the real 1222-entry
  corpus), and `library_list/info/search/import` (Gate 26; import preview-only
  by default). Tool count 57 → 62.
- **Protocol/ops completeness implemented and gated** — per-tool disable +
  aliases (`tool_settings`, env-configurable), usage `analytics` + rotating
  debug journal, and MCP Apps (`ui://ahk/inspector`) (Gate 27). Tool count
  62 → 64. v2/v2.1 oracles mapped into the worktree (gitignored) so the three
  oracle-dependent gates now pass.
- **P4 core implemented and gated** — file tools (`file_view/list/create/edit`)
  behind a path allowlist + symlink guard, `active_file`, and VS Code
  integration (`vscode_open/problems`); file writes gated by elicitation
  (Gate 28). Tool count 64 → 71.
- **Watch + rename apply implemented and gated** — `watch_validate`
  (start/stop/status, mtime polling re-runs `check` on change) and `navigate`
  rename `apply:true` (writes the WorkspaceEdit through the path policy)
  (Gate 29). Tool count 71 → 72.
- **Evals + Claude hook implemented** — assertion-based MCP eval harness
  (`evals/mcp-evals.json` + `test/test_evals.py`, Gate 30, 10 evals) and a
  Claude Code PostToolUse hook (`.claude/hooks/validate-ahk.ps1`) that validates
  edited `.ahk` files via `check` (proven: invalid → exit 2, valid → exit 0).
- **Streamable HTTP MCP transport implemented and gated** — `--http-mcp` /
  `AHK_MCP_HTTP_MCP` serves JSON-RPC over `POST /mcp` (loopback + bearer token),
  reusing the registry/task manager without touching the stdio loop; Gate 31
  (15 checks incl. stdio non-regression). v1 limits: no SSE push (poll
  `tasks/get`), elicitation stdio-only.
- **Prometheus metrics implemented** — `GET /metrics` on the HTTP MCP server
  exposes per-tool call/failure/duration counters in Prometheus text format
  (reuses the analytics counters; Gate 31 extended). Full OpenTelemetry
  (OTLP traces/spans) deliberately skipped as disproportionate effort.
- **Scope-aware library parse implemented and gated** — a `symbols` tool in the
  sibling Rust `ahk` walks the real parser AST (global/nested functions with
  container/scope, class methods/properties/fields/accessors with container +
  static, hotkeys, labels; strings/comments ignored). `library_catalog` uses it
  via the bridge when Rust is configured (`scopeAware: true`), heuristic
  fallback otherwise (Gate 32). Rust `ahk` master pushed to Forgejo.
- Still deferred (explicit, warrant dedicated focus): Studio macro-approval
  service, UIA snippet live-validation (third-party `UIA.ahk` license to verify),
  standalone REPL (AHK v2 has no dynamic eval), v1 docs corpus (no clean runtime
  source), portable DXT packaging, full OTel.

### Phase 0 — Immediate parity via aggregation (no code, S)

Register TrueCrime (or any dev-tools server) as an upstream:

```json
{ "action": "add", "name": "dev",
  "spec": { "command": "node", "args": ["<TrueCrime>/dist/index.js"],
            "env": { "AHK_MCP_TOOLSETS": "core,uia,library" },
            "exposure": "deferred" } }
```

This instantly exposes file/LSP/docs/library/UIA tools as `dev__*` behind
`tool_search`/`tool_call`/`pipeline_run`, with zero new code. Caveats: requires
Node + `npm run build` in that tree; v2-only; their path allowlist applies.
Phase 0 is both the stopgap and the permanent fallback for items we choose not
to build natively below.

### Phase 1 — Protocol foundation (M)

Prerequisite for most later items; pure hub work, no new domain logic.

| # | Item | Design sketch | Effort |
|---|---|---|---|
| 1.1 | Version negotiation: accept 2025-06-18 (and later 2026-07-28 `_meta` envelope) | `main.cpp` initialize: echo client's supported revision when known; keep 2025-03-26 fallback | S |
| 1.2 | `structuredContent` + `outputSchema` for built-ins | extend `MakeTool` (`tools_internal.h`, `tools_schema.cpp`) with optional output schema; start with `check`, `run`, `version`, `oracle_config`, `key_history`, `debug_sessions`; text stays for humans | M |
| 1.3 | Tool annotations + titles | one static table in `tools_schema.cpp`: mutating = `run`, `var_set`, `key_history` (dispatch/toggle/reclaim), `debug_terminate`, `oracle_config` set/clear, `upstream_config` add/remove; destructive subset flagged; everything else `readOnlyHint` | S |
| 1.4 | Elicitation for destructive ops | capability-gated `elicitation/create` round trip: router needs an outbound-request slot (pending id → response) while a tool call is in flight; first users: `var_set`, `key_history dispatch`; must respect `--lock-config` | M |

Acceptance: Gate 1 (protocol) extended — initialize negotiation matrix,
schema validation of `structuredContent`, annotation snapshot; negative
control: malformed client revision must not crash or silently downgrade.

### Phase 2 — Knowledge & live inspection (highest user value)

| # | Item | Design sketch | Effort |
|---|---|---|---|
| 2.1 | `doc_search` + docs resources | corpus **fetched at runtime** (extend `fetch-oracles` with a docs item; license check first — see §5), cached under `oracles/docs/`; reuse BM25 from `tool_index.cpp`; expose `ahk://docs/*` resources after 2.4; dialect-tagged (v1/v2) | M |
| 2.2 | UIA inspection toolset (`uia_windows/tree/find/element/under_cursor/highlight`) | **P1 — build natively** (owner decision): **native C++ COM UIA client in the hub** (dialect-independent, no AHK dependency): read-only property/pattern-availability walks, property-chain paths, compact tree rendering; highlight = click-through layered overlay. Alternative (faster, weaker): run TrueCrime's MIT inspector scripts under an oracle with NOTICE attribution. Keep our zero-popup/security model; never invoke patterns | L |
| 2.3 | `prompts/list`+`get`, `completion/complete` | small static prompt catalog (debug workflow, hotkey audit, parity diff); completion over tool names, oracle names, session ids | S |
| 2.4 | `resources/list`/`read`/`subscribe` + `resourceUpdated` | expose runtime state (`ahk://session/<id>/key-history`, `…/trace`, docs); hash-deduped update notifications on the existing stdout serializer | M |
| 2.5 | Analytics + ops page | per-tool counters (calls/success/duration) in `ToolRegistry`; `analytics` tool; ops tab in the existing Live Inspector (no new server) | S–M |

Acceptance: new Gate 21 (docs/RAG: known-item retrieval + empty-corpus
behavior), Gate 22 (UIA: live Notepad/Explorer walk, path re-resolution after
restart, read-only proof — negative control: a pattern-invoking probe must be
rejected), Gate 23 (resources/prompts/completion/analytics).

### Phase 3 — Dev-time conveniences (selective; aggregate by default)

| # | Item | Recommendation | Effort |
|---|---|---|---|
| 3.1 | THQBY LSP navigation (`navigate`: symbols/definition/references/rename-preview) | **P1 — build natively** (owner decision): spawn the user-installed or runtime-fetched THQBY `server.js` (never redistribute), reuse DAP `Content-Length` framing; text-search fallback marked `approximate`; rename is preview-only while file tools stay P4 | M–L |
| 3.2 | File tools + path allowlist + symlink guard | **defer/aggregate**: host agents (MCode/Claude) already own file editing; if built, port the allowlist+symlink model before any write tool | M |
| 3.3 | Library catalog (scan/info/import/search) | optional; scanner over `Lib/` dirs + fuzzy symbol index; import = copy with attribution | M |
| 3.4 | Watch-mode validation + check cache | optional; `ReadDirectoryChangesW` watcher feeding existing `check`; cache keyed by content hash | M |
| 3.5 | Standalone REPL eval with reset | optional; our session-bound `eval`/`call` is strictly more powerful inside a debug session; a REPL process mode only helps non-debug use | M |
| 3.6 | Per-tool disable + parameter aliases | cheap QoL from `tool-settings` style config; do alongside 1.3 | S |

### Phase 4 — Async & reach

| # | Item | Design sketch | Effort |
|---|---|---|---|
| 4.1 | Async tasks (`tasks/get`/`cancel`, `taskSupport` metadata) | long ops (`run`, `probe_matrix`, `diff_trace`, `pipeline_run`) return a task handle; session threads already exist; add timeout + per-principal concurrency caps; notifications on completion | L |
| 4.2 | Streamable HTTP MCP transport | reuse the loopback HTTP server (`web_ui.cpp`) + SSE experience: `POST /mcp` with `Mcp-Session-Id`, GET SSE stream; loopback-bind + token by default, remote only behind an explicit flag (mirror their `AHK_MCP_ALLOW_REMOTE_DEBUG` caution) | M–L |
| 4.3 | MCP Apps (`ui://` inspector/analytics app) | after 2.4; package the existing Live Inspector views as `text/html;profile=mcp-app` resources for capable clients | M |
| 4.4 | OTel/Prometheus export | optional; counters from 2.5 behind a flag | M |

### Phase 5 — Ecosystem

| # | Item | Effort |
|---|---|---|
| 5.1 | Assertion-based tool evals (JSON corpus + grader) on top of `test/run.py`; optional LLM task evals later | S–M |
| 5.2 | Claude Code setup script + post-edit `check` hook (their `validate-ahk.ps1` equivalent) + portable extension/DXT packaging | S–M |
| 5.3 | Debug journal file (rotating `logs/ahk-mcp.log` of high-level tool actions) | S |

### Explicit non-goals / defer

- **Docker** — native Windows product; installers already cover distribution.
- **ChatGPT `search`/`fetch` SSE** — niche compatibility shim.
- **Studio macro-approval service** — overlaps `run` + DAG; revisit only on
  concrete demand for human-in-the-loop macro approval.
- **Code-execution wrapper generation** — our Tool RAG + DAG already solve the
  schema-context problem they target.
- **Legacy alias tools, alpha versioning, sampling enhancer** — hidden even
  upstream; no parity value.
- **Icons** — cosmetic; can ride along with 1.3 if desired (inline SVG, no
  network).

### Suggested sequencing (superseded by owner priorities above)

```
P1 now: 2.2 UIA + 3.1 navigate (native, this branch)
P2 next: Phase 1 protocol base + 2.3/2.4 prompts/resources/completion + 4.1 tasks
P2 then: 2.1 docs + 3.3 library
P4:      everything else, only on demand
```

---

## 5. Cross-cutting risks (verify before building)

1. **Docs corpus license** — TrueCrime bundles JSON derived from AutoHotkey
   documentation. AHK is GPL-2.0; our repo is Apache-2.0 and claims zero
   bundled AHK source/binaries. *Unverified whether the docs extract carries
   GPL obligations.* Mitigation: fetch at runtime like oracles, never bundle;
   confirm license text before shipping the fetch item.
2. **UIA helper provenance** — TrueCrime's inspector scripts are MIT (portable
   with NOTICE attribution). If we instead depend on Descolada's `UIA.ahk`
   library for snippets, check its license separately. The native-COM route
   avoids both dependencies.
3. **THQBY redistribution** — **verified 2026-12-15: the extension is
   LGPL-3.0** (v3.1.3, `oracles/lsp/thqby/extension/package.json`). Spawning it
   as a separate process (user-installed copy or runtime fetch into gitignored
   `oracles/lsp/`) keeps it at arm's length; never bundle it in the repo or
   installers. `languageId` is `ahk2`; server entry `server/dist/server.js`.
4. **Protocol drift** — 2026-07-28 features (icons, per-request envelope,
   tasks) are recent; pin the spec revision per feature and keep the
   2025-03-26 fallback path tested.
5. **Token budget** — every added schema costs context in full profile; keep
   compact at 9 and route discovery through `tool_search`.
6. **Shared worktree** — sibling sessions may touch this tree; re-read before
   editing, stage by explicit path, never `git add -A`.

## 6. Evidence appendix (absence checks on our side)

All greps over `src/` of this worktree, 0 hits: `uia|UIAutomation`, `thqby`,
`\blsp\b`, `doc_search`, `prometheus|opentelemetry`, `file_edit|file_view`,
`library_catalog`, `"repl"`, `tasks/get`, `elicitation`, `resources/list`,
`prompts/list`, `completion/complete`; `resources/|prompts/|elicitation` over
`src/hub` matched only `tools/list_changed` plumbing. No `Dockerfile*` in the
tree. Built-in `structuredContent`/`outputSchema`/`annotations`: absent
(passthrough only, `tools.cpp:187-188`). Tool count: 50 `MakeTool(`
registrations in `tools_schema.cpp` (header comment "45" stale).

TrueCrime counts: 55 registered handlers (`tool-registry.ts`: 41 array entries
+ 4 library + `AHK_Cache_Stats` + `ahk-parse-ast` + 6 UIA + `search`/`fetch`);
45 advertised (`tool-metadata.ts`: 12 core + 3 debug + 4 library + 6 uia +
4 extras + 16 legacy); 6 registered-but-hidden per `tool-metadata.ts:275-276`.
