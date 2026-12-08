# ahk-mcp-injector

In-memory MCP debugger, flight recorder, profiler, hardware watchpoint, crash telemetry, and optional GhydraMCP reverse-engineering supervisor for **unmodified vanilla AutoHotkey** (`v1.1`, `v2.0`, `v2.1-alpha`, `AutoHotkey_H v1/v2`, x64 and x86).

## Architecture

- **`bin/ahk-mcp-hub.exe` (x64)**: MCP JSON-RPC 2.0 stdio server, multi-oracle router (`auto`, `v1`, `v1-x86`, `v2`, `v2.1`, `v2.1-x86`, `h-v1`, `h-v2`, plus `--oracle` / `AHK_MCP_ORACLE_*`), isolated Win32 Desktop + Job Object supervisor, embedded loopback `127.0.0.1:0` DBGp server, diff-trace comparator, and optional WinHTTP GhydraMCP REST client (`--ghydra-url` / `GHYDRA_MCP_URL` / auto-discovery `127.0.0.1:8192..8207`).
- **`bin/ahk-mcp-inject-x64.exe` & `bin/ahk-mcp-inject-x86.exe`**: Architecture-matched launchers & live-process attachers spawning suspended targets or opening running AutoHotkey PIDs and injecting the matching payload DLL.
- **`bin/ahk-mcp-payload-x64.dll` & `bin/ahk-mcp-payload-x86.dll`**: Clean-room in-process payload providing:
  - Synchronous IAT dialog suppression & CRT/kernel exit trace flush (`MessageBox*`, `DialogBox*`, `TaskDialogIndirect`, `ExitProcess`, `exit`, `_exit`)
  - 3-tier memory discovery (SHA-256 JSON profile in `profiles/` -> `.rdata`/`.text` XRef scanner -> capability bitmap)
  - Clean-room x64 & x86 instruction-length decoder & inline prologue hooks on `Debugger::PreExecLine` (SPSC ring flight recorder, QPC line profiler, conditional/hit-count/logpoint rules)
  - Opt-in Win32/DllCall boundary IAT tracing (`file`, `window`, `registry`, `dll`)
  - Main-thread safepoint dispatcher (`WndProc` subclass + `PreExecLine` + DBGp `status` hook), COM `IDispatch::Invoke` function caller (`call`), live expression evaluator (`eval`), and `AHK_ATTACH_DEBUGGER` live DBGp attach/detach
  - Vectored Exception Handler (`veh_guard`) for `DR0`–`DR3` hardware watchpoints and native fault crash telemetry (registers, module+RVA backtrace, current AHK line, recent ring trace)

## Build & Profiles

Requires Visual Studio Build Tools / MSVC (x64 & x86):

```powershell
.\build.ps1
```

To regenerate verified Tier-1 PE offset profiles in `profiles/` from local vanilla binaries:

```powershell
python tools\probe_profile.py
```

Included verified profiles in `profiles/`:
- `ahk-v1.1.37.02-x64.json`, `ahk-v1.1.37.02-x86.json`
- `ahk-v2.1-alpha.39-x64.json`, `ahk-v2.1-alpha.39-x86.json`, `ahk-v2.1-alpha.40-x64.json`
- `ahk-h-v1-x64.json`, `ahk-h-v2-x64.json`

## MCP Usage

```powershell
.\bin\ahk-mcp-hub.exe
```

Optional CLI flags & environment variables:
- `--oracle <name>=<path>` (repeatable) or `AHK_MCP_ORACLE_<NAME>=<path>`
- `--profiles-dir <dir>`
- `--ghydra-url http://127.0.0.1:8192` or `GHYDRA_MCP_URL` (auto-probes `127.0.0.1:8192..8207` when unset)

### Exposed MCP Tools (33)

| Category | Tools |
|---|---|
| Routing & Validation | `version`, `check`, `run` |
| DBGp Debug Control | `debug_launch`, `debug_attach`, `debug_detach`, `debug_terminate`, `debug_sessions`, `debug_continue`, `debug_pause`, `debug_step` |
| Breakpoints & Stack | `breakpoint_set` (line, exception, `condition`, `hit_condition`/`hit_value`, `log_message`), `breakpoint_list`, `breakpoint_remove`, `breakpoint_update`, `stack_get`, `vars_get`, `var_set` |
| Flight Recorder & Profiler | `trace_control` (including `win32_categories`), `trace_read`, `profile_get` |
| Runtime Inspection & Eval | `symbols_list`, `runtime_inspect`, `eval`, `call` |
| Hardware Watchpoints & Diff | `watchpoint_set`, `watchpoint_remove`, `diff_trace` |
| Optional GhydraMCP Bridge | `ghydra_status`, `ghydra_decompile`, `ghydra_xrefs`, `ghydra_sync_crash`, `ghydra_discover_profile` |

## Testing

Run all 7 verification gates:

```powershell
python -I test\run.py
```

Test suites:
- `test/test_protocol.py` — MCP JSON-RPC 2.0 protocol, oracle routing, large payloads, `A_Args`, ambiguity detection
- `test/test_desktop_isolation.py` — Isolated desktop suppression, warnings/errors/throws, Job Object hang kill, fault codes, zero desktop leaks
- `test/test_debugger.py` — Interactive DBGp launch/step/breakpoints/vars/stack/pause across x64/x86 dialects, `symbols_list`, `runtime_inspect`, `eval`, `call`, live `debug_attach`/`debug_detach`, safepoint concurrency
- `test/test_tracer_profiler.py` — 100k-loop tracing & QPC profiler hotspots, live session trace, conditional/logpoint/hit-count breakpoints, full `v1` preparse validation
- `test/test_corpus_parity.py` — Side-by-side verdict + error line parity against `ahk-headless` across stratified corpus scripts
- `test/test_advanced.py` — Real native `0xC0000005` VEH crash telemetry, `h-v2` safe check telemetry, `DR0` hardware watchpoints, Win32 IAT boundary tracing, `diff_trace`
- `test/test_ghydra.py` — Offline GhydraMCP degradation and mock HATEOAS REST verification (rebasing, decompile, xrefs, crash comment sync, profile discovery)
