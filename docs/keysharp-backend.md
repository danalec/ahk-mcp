# Keysharp backend

In-process MCP/debug backend for **unmodified (vanilla) Keysharp** — the C#
AutoHotkey v2 implementation (`keysharp-org/Keysharp`). Mirrors the AutoIt
module's shape (`src/agent/autoit.*`): a target-specific agent
backend, a hub dialect with oracle discovery, one-shot check/run, debug launch
and live attach. No Keysharp source is modified; the sibling checkout is only
built and run.

Merged into `main`. Verified on this Windows host (2026-12-15) against
Keysharp **0.0.0.19 Debug and Release, net10.0-windows**, .NET 10 runtime, x64.

## Architecture

```
ahk-mcp.exe (hub)
  ├─ DBGp over TCP ──────────────► Keysharp's native /Debug interface
  │    run/step/break/stack/vars/breakpoints (Keysharp.Core/Runtime/Debugging)
  └─ named pipe ─► ahk-mcp-agent-x64.dll (loaded, src/agent)
                     ├─ keysharp.cpp: Detect → hostfxr bootstrap → framed pipe RPC
                     └─ ahk-mcp-keysharp-bridge.dll (managed, src/agent/keysharp-bridge)
                          reflection over Script.TheScript: ping/inspect/symbols
```

Two independent channels, one session:

1. **DBGp (native, no agent needed for it).** Keysharp implements the same
   DBGp surface AHK v2 speaks: `feature_get/set`, `run`, `step_into/over/out`,
   `break`, `stop`, `detach`, `stack_depth/get`, `context_names/get`,
   `property_get/value/set`, `breakpoint_set/get/update/remove/list` (line +
   exception), `source`, `stdout/stderr`, `typemap_get`. The hub's existing
   `DbgpServer` drives it unchanged: launch with `/Debug=127.0.0.1:<port>`,
   accept the outbound connection, `ConfigureDefaults`, entry break.
   Instrumentation (`DebugCheckpoint.Hit/Leave` per statement) is compiled in
   whenever `/Debug` is present (`Runner.cs`: `DebugInstrumentation =
   DebugAddress != null`).
2. **In-process agent + CLR bridge.** The launcher loads the same agent DLL as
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
- Launch-suspended startup means the CLR is not up yet: the backend waits for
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

Proof: **Gate 33** = exercised live by `test/test_keysharp.py`; **source** =
implemented by Keysharp and verified in its source, not exercised by the gate.

| ahk-mcp resource | Keysharp mechanism | Status | Proof |
|---|---|---|---|
| check (`/validate`) | `Keysharp.exe --validate` out-of-process; parses `file line:col: msg` | full | Gate 33 |
| run one-shot | in-process agent + `/ErrorStdOut`, stdout/stderr capture | full | Gate 33 |
| debug_launch entry break | native DBGp `/Debug` (30 s accept window for cold Roslyn compile) | full | Gate 33 |
| step over | native DBGp | full | Gate 33 |
| step into / step out | native DBGp (into enters the callee, out stops at the caller line) | full | Gate 33 |
| break / pause | native DBGp | full | source |
| stack_get | native DBGp (stop line asserted) | full | Gate 33 |
| stack_depth / context_names / typemap_get / source | native DBGp | full | source |
| vars_get / var_set | native DBGp `context_get` / `property_set` while paused (set + read back) | full | Gate 33 |
| line breakpoints | native DBGp `breakpoint_set` (stop line asserted) | full | Gate 33 |
| exception breakpoints | native DBGp `breakpoint_set type=exception` (caught throw) | full | Gate 33 |
| live debug_attach | `Keysharp.exe --attach=host:port <pid>` (target must run with `/Debug`); a second attach after `debug_detach` re-arms the bridge (`g_stopping` reset, cached hostfxr entry, fresh pipe) | full | Gate 33 |
| runtime_inspect | CLR bridge: scriptPath, mainThreadId, pseudoThreadId, debuggerAttached, instrumented, modules | full | Gate 33 |
| symbols_list | CLR bridge: builtin catalogue (`Vars.AhkDeclaredNames`) + script functions from loaded unit types | full | Gate 33 |
| modules_list | native module snapshot (`CreateToolhelp32Snapshot`, generic) + managed assemblies (`AppDomain`, name/version/location/dynamic) | full | Gate 33 |
| profile_get | hotspots aggregated from the line trace (per-location hit counts, file/line resolved, sorted desc) | full | Gate 33 |
| dialog shield (script MsgBox) | the IAT shield already intercepts Keysharp's MsgBox through a dialog path (suppresses it, but mis-extracts the text as the script name and returns IDCANCEL); the inline trampoline on `user32!MessageBoxW/A/ExW/ExA` additionally intercepts the direct P/Invoke call, capturing the **real message text and the correct button (IDOK)** | full | Gate 33 |
| dialog shield (error/warning forms) | inline hook of the JITted body of `ErrorDialog.Run` (the custom WinForms modal, not MessageBox); headless the detour returns `ErrorDialogResult.Continue` without showing, so the script runs past the warning | full | Gate 33 |
| memory_read | generic `VirtualQuery` + SEH-guarded read at any committed address (no AHK layout dependency); works for Keysharp unchanged | full | Gate 33 |
| gui_render (memory-only GUI) | inline user32 hooks (`CreateWindowExW`/`ShowWindow`/`ShowWindowAsync`/`SetWindowPos`) reuse the IAT shield's GUI detours; the hub `gui_render` tool (list/inspect/configure/show/hide) routes to the shield's tracked WinForms windows; `render_gui=False` suppresses `Gui.Show()`, `True` shows it | full | Gate 33 |
| eval | CLR bridge: runtime-import of an expression thunk reopening `__Main` (reads live globals), invoked on the script thread (inline while paused); the reopened unit is reclaimed from Keysharp's registry after the thunk runs | full | Gate 33 |
| call | same path as eval (`Func(args…)` with AHK-literal arguments) | full | Gate 33 |
| mem_trace (line ring trace) | native inline hook of the current executable checkpoint body: `DebugSession.OnCheckpoint(self, frame)` while a debugger is attached (tier-1 JIT inlines the tiny `Hit` into hot callers) and `DebugCheckpoint.Hit(frame, location, column)` without a debugger; the bridge resolves the precode/stub/thunk chain and a 200 ms monitor re-hooks when tier promotion moves the body or the anchor kind changes; file/line resolved via `Script.Units` | full | Gate 33 |
| hw_watchpoints (DR0-DR3) | the bridge resolves a script global to its managed static-field address (`ldsflda` via Reflection.Emit); `veh_guard` applies the hardware watchpoint on the script thread; the script survives repeated hits | full | Gate 33 |
| veh_crash | VEH crash telemetry initialized for Keysharp (generic, address-based) | full | source |
| key_history | unified `key_tracker` ring buffer backed by inline `user32.dll` trampolines (`SetWindowsHookExW/A`, `UnhookWindowsHookEx`, `RegisterHotKey`, `UnregisterHotKey`, `SendInput`, `keybd_event`, `mouse_event`) plus a passive `WH_KEYBOARD_LL` observer (active only when `block_hooks=false` and no proxied hook is running) | full | Gate 33 |
| hook virtualisation | inline `user32.dll` trampolines in `key_tracker` proxy/virtualize Keysharp P/Invoke `SetWindowsHookEx` and `RegisterHotKey` calls; `hotkeys`, `hooks`, `toggle_hooks`, `reclaim_hooks`, `dispatch` (`WM_HOTKEY` / `KBDLLHOOKSTRUCT`), and `conflicts` marshal onto the script's UI thread via `Bridge.cs` (`run_native`) | full | Gate 33 |
| timeline / speedscope export | ride on the line trace via the hub `trace_read` command (routed to the Keysharp buffer; events carry `kind=1` line); `caps.mem_trace=true`; `trace_export` speedscope verified | full | Gate 33 |
| diff_trace | runs the script on two interpreters with trace and diffs line events; Keysharp one-shot trace needs `/Debug` instrumentation (a closed-port `/Debug=127.0.0.1:1` instruments without a debugger) + the inline `ExitProcess` flush | full | Gate 33 |

`caps.eval` in the hello is a capability hint snapshotted before the bridge connects; it
is not readiness. The hub does not gate the eval tool on it (the agent returns a graceful
"bridge not ready" until the bridge passes its self-test); actual readiness is
`runtime_inspect.evalReady`.

### How eval/call works (and the two traps that hid it)

A runtime import that reopens `__Main` reads the running script's globals and returns
the expression value. Proven with vanilla `Keysharp.exe` (no agent):

```autohotkey
; New.ahk — directives first, then reopen __Main
#NoTrayIcon
#SingleInstance Off
#ErrorStdOut
#Module __Main
Resolve() {
    return g_base + 2 * 3
}
```
```autohotkey
; main.ahk
g_base := 10
Module.Import("New.ahk")
Api := Module.Import("__Main")
FileAppend(Api.Resolve(), "*")   ; prints 16
```

The bridge generates a thunk `McpEvalN() { return (expr) }` reopening `__Main`,
`Module.Import`s it, and invokes the lowered method. While the script runs the work is
marshalled to the script thread (`UIEventScheduler.EnqueueCallback`); while stopped at a
DBGp breakpoint it runs inline on the bridge thread (no script code runs concurrently).
Two details made the first attempts fail and are worth pinning:

- **The thunk is not on `EntryModuleType`.** A reopen loads a *nested* type
  `…Program+KS_File_0+KS_Reopened_N`; the `FN_` method lives there. The bridge scans the
  loaded assemblies for it rather than reflecting the entry type.
- **Keysharp canonicalises the function name's case.** `McpEval1` lowers to
  `FN_Mcpeval1`, so an exact-case `GetMethod("FN_McpEval1")` misses it; the lookup is
  case-insensitive (`BindingFlags.IgnoreCase`).

Side effect and reclaim: each eval runtime-imports a small reopened module. Keysharp's
unit registry is append-only and has no public module-unload API, so the bridge reclaims
the instance the import just added once the thunk returns (`TryReclaimEvalImport` in
`Bridge.cs`): it validates the shape, then rewrites Keysharp's `ScriptUnits` state and
the `ModuleImports` compiled-graph/import cache without that instance, and drops its
gates/registrations/extension names. A module whose snippet declared new names (e.g. a
reference to an unknown global becomes an extension variable) is kept, so later code
and evals still see those names; `runtime_inspect` reports `evalReclaims`, `evalKept`, `evalUnloaded` and
`evalLastSkipped`. To unload reclaimed eval assemblies as well, `Bridge.cs` loads
pure eval imports into a collectible `EvalLoadContext` (`AssemblyLoadContext` with
`isCollectible: true`, delegating shared/unit resolution back to Keysharp's
`ProgramLoadContext`); once `TryReclaimEvalImport` drops the unit references, the
bridge calls `evalAlc.Unload()` and forces collection outside the `[NoInlining]` eval
frame while keeping contexts alive when an eval declared new globals. Measured in
Gate 33: after four evals the unit list stays at **1 module** and `AppDomain`
managed assembly count in `modules_list` stays flat (`evalUnloaded >= 4`), while an
eval that declares a new name increments `evalKept` and keeps its variables
readable across subsequent evals.

Cost stays flat — ~1.2 s for the first (cold Roslyn compile) then ~60–70 ms steady;
`FindThunk` scans newest assembly first so the lookup does not degrade as units grow.
The runtime-imported `McpEval*` names are filtered out of `symbols_list`. Simple identifiers
(`foo`, `obj.bar`) take the hub's DBGp `property_get` fast path; the bridge thunk
handles compound expressions.

Gaps are reported explicitly by the tools (AutoIt precedent: `Call` was a
documented gap, not a silent failure).

### How the managed line trace hook works (precode chain, tiering, anchor)

The AHK tracer inline-hooks `PreExecLine`, a native function with a stable address that
every line execution calls directly. Keysharp's per-statement checkpoint is the managed
`DebugCheckpoint.Hit`, so the same trampoline engine applies — but with several traps:

- `MethodInfo.MethodHandle.GetFunctionPointer()` returns a **precode**, whose first bytes
  are `FF 25 …` (`jmp qword ptr [rip+disp32]`). Hooking the precode installs fine but
  **never fires**, because JITted call sites call the body directly (measured:
  `hookInstalled=True`, `count=0`).
- Under tiered compilation the precode target moves: first a call-counting stub
  (`48 8B 05 … 66 FF 08 … FF 25 …`), then a fixup precode (`4C 8B 15 … FF 25 …`), a
  `48 B8 imm64 FF E0` thunk or a `E9 rel32` jump stub pointing at the promoted body. The
  bridge follows the whole chain (`ResolveCode`) and returns the executable body; it stops
  at the agent's current hook target so it does not follow the agent's own `E9` patch.
- **Tier-1 inlining of `Hit`.** In a Release Keysharp build a hot script method is
  promoted to tier 1, which **inlines** the tiny `DebugCheckpoint.Hit` into its caller;
  the hook on `Hit` then stops firing even though the body did not merely move (measured
  on Release: hot loop trace events dropped to 0 after promotion). With a debugger
  attached the anchor is therefore `DebugSession.OnCheckpoint(self, frame)`, which is too
  large to inline and still runs for every statement; the detour reads
  `CallStack.Frame.Location` at an offset discovered by a sentinel scan (managed class
  layouts cannot be marshaled with `Marshal.OffsetOf`). Without a debugger (one-shot
  `diff_trace`) the anchor is `DebugCheckpoint.Hit(frame, location, column)`.

A 200 ms monitor (`TraceMonitorProc`) polls `trace_body`; when tier promotion moves the
body or the anchor kind changes it installs a new hook on the current target and retires
the old one (same-kind swaps install first; kind changes remove first so the old detour
never calls a trampoline with a different signature). `runtime_inspect aspect:"trace_target"`
reports `hookTarget`, `currentBody`, `matches`, `kind`, `locationOffset`, `rehooks` and
`installs`. `Script.Units.GetSourceLine/GetSourceFile` resolve file/line at read time.

This is why an earlier "native hook is blocked" conclusion was wrong: the hook target was
the precode, not the body. Harmony was tried first but Lib.Harmony 2.3.3/2.4.3 fail on the
.NET 10 runtime (MonoMod `ILGeneratorProxy<TTarget>` generic-constraint violation); the
native trampoline needs no such dependency.

Verified: Debug Keysharp has `DebuggableAttribute.IsJITOptimizerDisabled=True`, so no
tier promotion occurs there; the Release build (Gate 33 swaps the oracle to the sibling
`bin\Release` build when present) promotes the hot anchor, `rehooks` increments, the hook
target equals the new `currentBody`, and tracing keeps recording after `trace_clear`.
`debug_detach` (`hook::Remove`) completes without crashing the script. The trace is
exposed both via `runtime_inspect aspect:"trace"` and the hub `trace_read` command
(`caps.mem_trace=true`, events `kind=1`).

Re-attach: a second `debug_attach` into a process that was attached and then detached
re-arms the bridge. `keysharp::Initialize` clears `g_stopping`, reuses the hostfxr bridge
entry cached on first load (a second `load_assembly_and_get_function_pointer` is not
relied on), creates a fresh unique pipe, and reinstalls the key/dialog/trace hooks and
monitor. Gate 33 does attach -> detach -> attach on the same PID and checks the paused
state, `bridgeReady`, eval and the re-armed trace hook before detaching again.

## Build & test

```powershell
# vanilla Keysharp (sibling checkout, unmodified)
dotnet build ..\..\Keysharp\Keysharp.sln -c Debug   # from ahk-project root
# optional: Release build has tiered JIT on, enabling the tier-promotion rehook check
dotnet build ..\..\Keysharp\Keysharp\Keysharp.csproj -c Release

# ahk-mcp (builds the managed bridge with dotnet, then hub/launcher/agent)
.\build.ps1

# Gate 33 (skips cleanly when no Keysharp build is discovered)
python test\test_keysharp.py
```

Gate 33's eval-reclaim and re-attach checks run against the discovered Keysharp build;
the trace tier-promotion re-hook check swaps the in-memory oracle to the sibling
`bin\Release` build when it exists and prints `SKIP` otherwise (the Debug oracle has JIT
optimizations disabled, so it never promotes).

Oracle discovery registers `keysharp` from the sibling checkout's
`Keysharp\bin\{Debug,Release}\net10.0-windows\Keysharp.exe` (worktree-aware
project resolution, same as the AHK oracles). An explicit path also resolves.

### AHK regression (shared code paths)

The Keysharp work touches shared code (`dllmain.cpp`, `session.cpp`, `iat_shield.cpp`,
`router.*`), all gated behind `g_is_keysharp` / `IsKeysharp()` so the AHK path is
unchanged. Verified against the AHK oracles discovered from the main checkout
(`ahk-mcp\oracles\{v1,v2,v2.1,h-v1,h-v2}`): `test_debugger.py` (launch/step/breakpoints/
vars/eval/attach across v2.1, v2.1-x86, v1, h-v1, h-v2) and `test_desktop_isolation.py`
(IAT shield, MsgBox suppression, runtime-error and fault reporting) both pass with 0
failures.

## Hardening increments (implemented 2026-12-15)

1. **Eval module growth** — the bridge reclaims the reopened eval module after each eval
   (`TryReclaimEvalImport`, see "How eval/call works"); `runtime_inspect` stays at 1 unit
   across repeated evals, and modules that declare new names are kept. Remaining limit:
   the snippet assemblies themselves remain loaded in Keysharp's non-collectible
   `ProgramLoadContext`; a Keysharp-side module-unload API over collectible import
   contexts would be needed to reclaim their memory too.
2. **Trace tiering** — the bridge resolves the full precode/stub/thunk chain, uses
   `DebugSession.OnCheckpoint` as the anchor while a debugger is attached (tier-1 JIT
   inlines `DebugCheckpoint.Hit` into hot callers), and the 200 ms monitor re-hooks when
   tier promotion moves the body or the anchor changes. Proven on the Release Keysharp
   build (Gate 33); Debug has JIT optimizations disabled and does not promote.
3. **Re-attach into an already-attached process** — fixed: `Initialize` clears
   `g_stopping`, reuses the cached hostfxr bridge entry and creates a unique pipe; a
   second `debug_attach` after `debug_detach` re-arms the bridge, eval and trace hooks
   (Gate 33).

Key history captures input on the session's own desktop: a non-headless (interactive)
session records real user input; a headless session on an isolated desktop only records
input sent on that desktop (the gate sends via `SendInput` on the interactive
desktop, so its key-history case runs non-headless).
