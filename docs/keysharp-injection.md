# Keysharp injection backend

In-process MCP/debug backend for **unmodified (vanilla) Keysharp** — the C#
AutoHotkey v2 implementation (`keysharp-org/Keysharp`). Mirrors the AutoIt
module's shape (`src/agent/autoit.*`, branch `autoit`): a target-specific agent
backend, a hub dialect with oracle discovery, one-shot check/run, debug launch
and live attach. No Keysharp source is modified; the sibling checkout is only
built and run.

Worktree: branch `keysharp`. Verified on this Windows host (2026-12-15) against
Keysharp **0.0.0.19 Debug, net10.0-windows**, .NET 10 runtime, x64.

## Architecture

```
ahk-mcp.exe (hub)
  ├─ DBGp over TCP ──────────────► Keysharp's native /Debug interface
  │    run/step/break/stack/vars/breakpoints (Keysharp.Core/Runtime/Debugging)
  └─ named pipe ─► ahk-mcp-agent-x64.dll (injected, src/agent)
                     ├─ keysharp.cpp: Detect → hostfxr bootstrap → framed pipe RPC
                     └─ ahk-mcp-keysharp-bridge.dll (managed, src/agent/keysharp-bridge)
                          reflection over Script.TheScript: ping/inspect/symbols
```

Two independent channels, one session:

1. **DBGp (native, no injection needed for it).** Keysharp implements the same
   DBGp surface AHK v2 speaks: `feature_get/set`, `run`, `step_into/over/out`,
   `break`, `stop`, `detach`, `stack_depth/get`, `context_names/get`,
   `property_get/value/set`, `breakpoint_set/get/update/remove/list` (line +
   exception), `source`, `stdout/stderr`, `typemap_get`. The hub's existing
   `DbgpServer` drives it unchanged: launch with `/Debug=127.0.0.1:<port>`,
   accept the outbound connection, `ConfigureDefaults`, entry break.
   Instrumentation (`DebugCheckpoint.Hit/Leave` per statement) is compiled in
   whenever `/Debug` is present (`Runner.cs`: `DebugInstrumentation =
   DebugAddress != null`).
2. **Injected agent + CLR bridge.** The launcher injects the same agent DLL as
   for AHK; `keysharp::Detect` recognises `Keysharp.exe` and routes
   eval/call/symbols/inspect/detach to the Keysharp backend instead of the
   AHK hooks (which do not apply to a .NET target). The backend loads the
   managed bridge into the running CLR and talks to it over a private framed
   pipe (uint32 LE length + UTF-8 JSON, same framing as `common/ipc`).

## The CLR hosting recipe (empirically verified)

Probed live before implementation (`bin/ks-probe`, gitignored scratch):

- `coreclr.dll` on .NET 10 **no longer exports `CLRCreateInstance`** — the
  legacy mscoree `ExecuteInDefaultAppDomain` path is dead.
- `hostfxr.dll` is already loaded in any .NET app. The working sequence:
  1. `hostfxr_initialize_for_runtime_config(<exe>.runtimeconfig.json, null, &ctx)`
     returns **1 = `Success_HostAlreadyInitialized`** for the running runtime
     (0 and 2 are also usable); the context is valid.
  2. `hostfxr_get_runtime_delegate(ctx, HDT_LOAD_ASSEMBLY_AND_GET_FUNCTION_POINTER /*5*/, &fn)`.
  3. `fn(bridgePath, L"Type, Assembly", L"Method", L"DelegateType, Assembly", null, &entry)`
     — **type names must be assembly-qualified**; a bare type name fails with
     `TypeLoadException` (0x80131522). `UNMANAGEDCALLERSONLY_METHOD` fails with
     0x80131509 here; the delegate-type form works.
  4. The delegate's `string` parameter needs `[MarshalAs(UnmanagedType.LPWStr)]`
     (default delegate marshalling is ANSI and truncates at the first wide NUL).
- Launch-suspended injection means the CLR is not up yet: the backend waits for
  `coreclr.dll` on a worker thread (as the AutoIt backend waits for its hidden
  window). `Script.TheScript` is set only after Roslyn compilation, so the
  bridge polls for it (up to 90 s) before connecting back.
- The bridge runs on a non-script thread; anything touching script state must
  marshal through the script's scheduler (the DBGp channel already does this
  for inspection while paused).
- **`Script.TheScript` is replaced between phases.** `Runner.cs` constructs a
  launch-phase `Script`, and `CompiledUnitLoader.cs` later constructs the
  execution-phase one; each constructor publishes itself as `TheScript`. A
  bridge that caches the first instance it sees reads stale state (no debugger,
  no loaded units) forever — the bridge re-reads the singleton on every request.
- `--validate` diagnostics are `file line:col: message` lines (exit 1), e.g.
  `script.ahk 5:1: expected ')' in parenthesized expression but found end of file`.
  The file name may contain spaces, so the parser tries each space until the
  following token parses as `line:col:`.

## Parity matrix vs the AHK agent

Proof: **Gate 22** = exercised live by `test/test_keysharp.py`; **source** =
implemented by Keysharp and verified in its source, not exercised by the gate.

| ahk-mcp resource | Keysharp mechanism | Status | Proof |
|---|---|---|---|
| check (`/validate`) | `Keysharp.exe --validate` out-of-process; parses `file line:col: msg` | full | Gate 22 |
| run one-shot | injected agent + `/ErrorStdOut`, stdout/stderr capture | full | Gate 22 |
| debug_launch entry break | native DBGp `/Debug` (30 s accept window for cold Roslyn compile) | full | Gate 22 |
| step over | native DBGp | full | Gate 22 |
| step into / step out | native DBGp (into enters the callee, out stops at the caller line) | full | Gate 22 |
| break / pause | native DBGp | full | source |
| stack_get | native DBGp (stop line asserted) | full | Gate 22 |
| stack_depth / context_names / typemap_get / source | native DBGp | full | source |
| vars_get / var_set | native DBGp `context_get` / `property_set` while paused (set + read back) | full | Gate 22 |
| line breakpoints | native DBGp `breakpoint_set` (stop line asserted) | full | Gate 22 |
| exception breakpoints | native DBGp `breakpoint_set type=exception` (caught throw) | full | Gate 22 |
| live debug_attach | `Keysharp.exe --attach=host:port <pid>` (target must run with `/Debug`) | full | Gate 22 |
| runtime_inspect | CLR bridge: scriptPath, mainThreadId, pseudoThreadId, debuggerAttached, instrumented, modules | full | Gate 22 |
| symbols_list | CLR bridge: script functions from loaded unit types | partial (no builtin catalogue yet) | Gate 22 |
| dialog shield | IAT shield installed; `/ErrorStdOut` covers load-time errors | partial — Keysharp raises runtime dialogs through WinForms/DllImport, not the PE IAT; scripts should carry `#ErrorStdOut` | source |
| eval | bridge reports unavailable | **gap** — needs a compiler-component bridge (compile snippet through Keysharp's own parser/Roslyn pipeline, run on the script thread) | — |
| call | bridge reports unavailable | **gap** — same path as eval | — |
| mem_trace (line/Win32 ring trace) | — | gap — `DebugCheckpoint.Hit` is the natural seam for a future managed trace | — |
| veh_crash / hw_watchpoints | — | not applicable to managed code; CLR errors surface via DBGp exception breakpoints | — |
| key_history / hook virtualisation | — | gap — Keysharp has its own InputHook surface to bridge later | — |
| timeline / speedscope export | rides on mem_trace | gap until trace exists | — |

Gaps are reported explicitly by the tools (AutoIt precedent: `Call` was a
documented gap, not a silent failure).

## Build & test

```powershell
# vanilla Keysharp (sibling checkout, unmodified)
dotnet build ..\..\Keysharp\Keysharp.sln -c Debug   # from ahk-project root

# ahk-mcp (builds the managed bridge with dotnet, then hub/launcher/agent)
.\build.ps1

# Gate 22 (skips cleanly when no Keysharp build is discovered)
python test\test_keysharp.py
```

Oracle discovery registers `keysharp` from the sibling checkout's
`Keysharp\bin\{Debug,Release}\net10.0-windows\Keysharp.exe` (worktree-aware
project resolution, same as the AHK oracles). An explicit path also resolves.

## Next increments

1. **eval/call**: compile snippets through the deployed
   `components/scripting` parser+compiler, execute on the script thread via
   `UIEventScheduler.EnqueueCallback`, read results back through the bridge.
2. **Dialog shield for .NET**: trampoline-hook `user32!MessageBoxW` (the repo
   already has `trampoline.cpp`) instead of relying on the IAT.
3. **Managed line trace**: subscribe at `DebugCheckpoint.Hit` for the timeline.
4. **Builtin symbol catalogue** and Keysharp InputHook key history.
