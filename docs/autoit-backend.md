# AutoIt & AutoItX backend

In-process MCP/debug backend for **unmodified AutoIt v3** (`AutoIt3_x64.exe` /
`AutoIt3.exe`, 3.3.18.0) and the **AutoItX** automation DLL (`AutoItX3_x64.dll` /
`AutoItX3.dll`), x64 and x86. No AutoIt binaries are bundled or committed
(`oracles/` is gitignored); the language module mirrors the AutoHotkey shape: a
target-specific agent backend, hub dialect + oracle discovery, one-shot
`check`/`run`, debug launch and live attach.

## Architecture

```
AutoIt v3:   launcher ── loads bitness-matched agent ──► AutoIt3_x64.exe / AutoIt3.exe
             agent: dialog shield + hidden-window safepoint + eval/call + DR0 line trace
             hub ◄── named pipe ──► eval, call, trace, breakpoints, pause/step, watchpoints, attach

AutoItX:     launcher (mode "autoitx") loads AutoItX3*.dll ──► starts the agent in-process (stays alive as host)
             agent: curated AU3_* export table (exact WINAPI prototypes) + expression evaluator
             hub tool `autoitx` (func + args) and `eval`
```

### Oracles

| Oracle | Binary | Notes |
|---|---|---|
| `autoit` | `AutoIt3_x64.exe` | AutoIt v3 64-bit interpreter |
| `autoit-x86` | `AutoIt3.exe` | AutoIt v3 32-bit interpreter |
| `autoitx` | `AutoItX3_x64.dll` | AutoItX 64-bit automation DLL |
| `autoitx-x86` | `AutoItX3.dll` | AutoItX 32-bit automation DLL |

Discovered automatically from `C:\Program Files (x86)\AutoIt3` (or the registry
`InstallDir`) — see [Oracles & Verified Checksums](./oracles-and-checksums.md).

## AutoIt v3 backend (`autoit`, `autoit-x86`)

- **Launch**: `debug_launch { "interpreter": "autoit" }` (or `"autoit-x86"`)
  spawns the interpreter with the script, loads the bitness-matched agent and
  connects the named pipe.
- **Safepoint**: the agent subclasses the interpreter's hidden window to run
  tasks on the script's main thread; a `DR0` execute breakpoint on the
  expression executor captures the live per-line context (needed for builtin
  dispatch and trace).
- **Capabilities**:
  - `eval` — expression evaluation (numbers, strings, `&` concatenation,
    arithmetic precedence, parentheses, unary signs, common string/math/bit
    builtins) using the live script context.
  - `call` — builtin function calls (e.g. `StringUpper('abc')` → `ABC`).
  - `trace_read` / `trace_control` — per-line flight recorder with real script
    line numbers.
  - **Interactive debugger** — `debug_pause`, `debug_step`, `debug_continue`,
    `breakpoint_set/list/remove`, `eval` while paused.
  - **Watchpoints** — `watchpoint_set` / `watchpoint_remove` (`DR1`–`DR3`).
  - `debug_attach` / `debug_detach` — pipe-only live attach (no DBGp interface).
- **`check`** runs `Au3Check.exe` out-of-process; **`run`** is one-shot through
  the in-process agent capturing stdout/stderr.
- The engine layout is **SHA-256 pinned** to AutoIt 3.3.18.0; other builds stay
  in safe mode (dialog shield + inspection only).

## AutoItX automation bridge (`autoitx`, `autoitx-x86`)

AutoItX is the DLL form of the AutoIt engine: a stable C automation API
(`AU3_*`) with no script loop.

- **Host**: `debug_launch { "interpreter": "autoitx" }` uses a launcher host mode
  that loads the DLL, starts the agent in-process and stays alive as the session
  host. No script source/file is required.
- **`autoitx` tool**: `{ "session_id": sid, "func": "WinGetTitle", "args": ["Program Manager", ""] }`
  invokes one of the curated `AU3_*` exports (omit `func` to list them), with
  exact WINAPI prototypes and out-string/out-RECT/out-POINT marshalling:

  `Sleep`, `error`, `IsAdmin`, `ProcessExists`, `ProcessWait`,
  `AutoItSetOption`, `WinExists`, `WinActivate`, `WinClose`, `WinWait`, `Run`,
  `WinGetHandle`, `WinGetTitle`, `ControlGetFocus`, `WinGetPos`, `ClipGet`,
  `ClipPut`, `MouseGetPos`, `PixelGetColor`, `Send`.

- **`eval` expressions**:
  - Native evaluator (in-process, SHA-gated): numeric expressions, string
    literals with `&` concatenation, arithmetic precedence/parentheses/unary,
    `@CRLF`/`@CR`/`@LF`/`@TAB`, and ~55 common AutoIt builtins
    (`StringUpper/Lower/Len/Left/Right/Mid/Reverse/Replace/InStr/Trim*/StripWS/Is*`,
    `StringFormat`, `Hex`, `Dec`, `Chr`, `Asc`, `Abs`, `Int`, `Number`,
    `Sqrt`, `Mod`, `Round`, `Floor`, `Ceiling`, trig/`Exp`/`Log`, `BitAND/OR/XOR/NOT/Shift`,
    `IsString/IsNumber/IsInt/IsFloat`, ...).
  - **AutoIt3 fallback**: what the automation DLL cannot evaluate in-process
    (variables `$x`, `Eval('gx')`, other `@macros`, AutoIt-only builtins such as
    `StringSplit`/`UBound`, parse leftovers) is forwarded by the hub to a
    one-shot **AutoIt3 `Execute()`** script (`via: "autoit"`). An optional
    `vars` object seeds `Global $name = value` for the expression:

    ```json
    { "session_id": "dbg-1", "expr": "$gx + 1", "vars": { "gx": 7 } }
    ```

    `@error = 1` (undefined variable / bad expression) is reported as
    `ok: false`.

## Known limits

- **Clipboard**: `ClipGet`/`ClipPut` dispatch correctly but the hub-spawned host
  runs on a window station where clipboard access is blocked; it is not asserted
  in the gate.
- **No trace/debugger/watchpoints for AutoItX** — the DLL runs no script loop.
- **No variable table in AutoItX**: variables only exist via the `vars` fallback
  described above (the native evaluator reports them as unsupported instead of
  failing silently).

## Verification

Run from the repository root (`python -I test\run.py`):

- **Gate 34 — `test/test_autoit.py`**: AutoIt v3 oracle discovery, `check`
  (Au3Check), `run`, `debug_launch`, safepoint, `eval`/`call`, trace, pause/step,
  breakpoints, watchpoints, live attach — **x64 and x86** against the real
  interpreter.
- **Gate 35 — `test/test_autoitx.py`**: AutoItX oracle discovery, hosted launch,
  `autoitx` `AU3_*` calls, eval (numbers/strings/builtins), AutoIt3 fallback
  with `vars`, and negative controls — **x64 and x86** against the real DLLs.
