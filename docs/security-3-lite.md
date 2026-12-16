# Security 3-Lite Architecture (`ahk-mcp` + Rust `ahk`)

Security **3-Lite** adds low-friction OS containment, elastic memory limits, secret isolation, config locking, `#Include` confinement, and hardened TCP authentication across `ahk-mcp.exe` and Rust `ahk` (`--mcp` / `--serve`), without breaking variable-sized projects or multi-tool DAG workflows.

---

## 1. Elastic RAM & Win32 Job Object Containment (`isolation::ScopedJob`)

Projects vary widely in script size and memory footprint, so `JobPolicy` defaults to `"auto"` and computes a host-aware limit via `GlobalMemoryStatusEx` (`ahk-mcp`: `ResolveElasticMemoryLimitBytes`; Rust `ahk`: `resolve_elastic_memory_limit_bytes`):

- **`"auto"` (default)**:
  - Starts at `70%` of current available physical RAM (`auto_avail_ratio = 0.70`).
  - When total physical RAM >= 8 GiB and available RAM > 4 GiB, reserves `4 GiB` of OS headroom (`avail - headroom_bytes`).
  - Clamps between a `2 GiB` floor (`min(2 GiB, total / 2)`) and an `80%` total physical RAM ceiling (`auto_total_max_ratio = 0.80`).
- **Explicit overrides**:
  - `"<N>%"` (`1%..95%` of total physical RAM)
  - `"<N>[B|K|KB|M|MB|G|GB]"` (fixed byte limit, minimum safe floor 64 MiB)
  - `"unlimited"` / `"none"` / `"off"` / `"0"` (disables `JobMemoryLimit` while keeping `KILL_ON_JOB_CLOSE`)

Additional Win32 Job protections enabled by default:
- `JOB_OBJECT_LIMIT_KILL_ON_JOB_CLOSE`: kills all spawned/debug/child interpreter processes if `ahk-mcp.exe` exits.
- `ActiveProcessLimit = 32` (`--max-procs <N>` / `AHK_MCP_MAX_PROCS` / `security.activeProcessLimit`).
- `JOBOBJECT_BASIC_UI_RESTRICTIONS` (`--no-ui-restrictions` / `AHK_MCP_UI_RESTRICTIONS=0` / `security.uiRestrictions: false`): blocks clipboard reads/writes, global atoms, display settings, `ExitWindows`, and external desktop switches from sandboxed processes.
- `run` reports measured peak commit/working set memory in `peakMemoryMB` via `ScopedJob::QueryPeakMemory`.

---

## 2. Environment Sanitization, Low Integrity & Binary Pinning

- **Environment secret sanitization (`sanitizeEnv: true` by default)**:
  - `BuildSanitizedEnvBlock` (C++) and `is_sensitive_env_name` (Rust) strip secret variables before spawning vanilla oracles, Rust `ahk`, or DBGp sessions — including `AHK_MCP_TOKEN`, `OPENAI_*`, `ANTHROPIC_*`, `GEMINI_*`, `GOOGLE_API_KEY`, `AWS_*`, `AZURE_*`, `GITHUB_TOKEN`, `GH_TOKEN`, `NPM_TOKEN`, `GHYDRA_*`, plus suffixes `_TOKEN`, `_SECRET`, `_API_KEY`, `_ACCESS_KEY`, `_PRIVATE_KEY`, `_PASSWORD`, `_PASSWD`.
  - Disable only for trusted local debugging with `--no-sanitize-env` / `AHK_MCP_SANITIZE_ENV=0` / `security.sanitizeEnv: false`.
- **Optional Low Integrity (`--low-integrity` / `AHK_MCP_LOW_INTEGRITY=1` / `security.lowIntegrity: true`)**:
  - Spawns target runtimes with a duplicated primary token lowered to Low Mandatory Integrity (`S-1-16-4096` via `CreateLowIntegrityToken`) on an isolated Win32 desktop created with SACL `S:(ML;;;;;LW)` (`ScopedDesktop::Create(..., true)`).
  - Prevents Medium-Integrity filesystem modifications outside explicitly permitted low-integrity locations.
- **Rust binary pinning & desktop isolation**:
  - `--rust-ahk-sha256 <hex>` (`AHK_MCP_RUST_AHK_SHA256` / `security.rustAhkSha256`) verifies the SHA-256 of the configured `ahk.exe` before spawning `ahk --mcp`.
  - `--no-rust-desktop-isolation` (`security.isolateRustDesktop: false`) opts out if GUI interaction on the default desktop is explicitly needed.

---

## 3. Runtime Config Lock & Frame Bounds

- **`--lock-config` (`AHK_MCP_LOCK_CONFIG=1` / `security.lockConfig: true`)**:
  - Allows read-only inspection (`oracle_config` `"action": "get"`, `upstream_config` `"action": "list"`).
  - Blocks runtime mutations (`set`, `clear`, `reload`, `save` on `oracle_config`; `add`, `remove`, `restart`, `refresh`, `save` on `upstream_config`) so an untrusted prompt/model cannot swap oracle paths, hashes, or upstream commands mid-session.
- **Bounded JSON-RPC line reading**:
  - `RustAhkClient::ReadLineLocked` enforces `security.maxFrameBytes` (default `16 MiB`).
  - Rust `ahk` (`sandbox::read_line_bounded`) caps incoming MCP stdio/TCP lines at `AHK_MCP_MAX_LINE_BYTES` (default `16 MiB`, handshake capped at `64 KiB`).

---

## 4. Rust `ahk` `--mcp` / `--serve` Hardening

- **`#Include` confinement (`includes.rs`, `mcp.rs`)**:
  - `IncludePolicy` is locked once at MCP startup; default is `ConfineTo(cwd)`.
  - Override via `AHK_MCP_NO_INCLUDE=1` (`DenyAll`), `AHK_MCP_INCLUDE_ROOT=<dir>` (`ConfineTo(<dir>)`), or `AHK_MCP_ALLOW_ANY_INCLUDE=1` (`AllowAll`).
- **Subprocess isolation (`AHK_MCP_ISOLATE=1`)**:
  - Executes MCP `run` inside a clean child `current_exe() --mcp` with stripped secret env vars (`AHK_MCP_ISOLATE=0` inside the child) and, on Windows, an isolated desktop + elastic Job Object (`AHK_MCP_MEM_LIMIT`).

---

## 5. Authentication Across Transports

| Channel | Mechanism | Notes |
|---|---|---|
| Local `stdio` (`ahk-mcp.exe` / `ahk --mcp`) | OS private pipe handles (`PROC_THREAD_ATTRIBUTE_HANDLE_LIST`) | No network listener; optionally pin `--rust-ahk-sha256` |
| TCP (`ahk --serve` <-> `--rust-ahk-tcp`) | First-line JSON token handshake `{"token":"<secret>"}` | Constant-time XOR compare (`the_token_is_the_one`), 5 s timeout, 64 KiB max line, 250 ms auth-fail backoff |
| Secret delivery for `--serve` | `AHK_MCP_TOKEN_FILE` / `--token-file <path>` (preferred) or `AHK_MCP_TOKEN` | Server refuses to start without a token and calls `remove_var("AHK_MCP_TOKEN")` before spawning script threads |
| Network exposure for `--serve` | Loopback only (`127.0.0.1`, `::1`, `localhost`) | Non-loopback refuses unless `AHK_MCP_ALLOW_REMOTE=1` (no TLS; use SSH/WireGuard/Tailscale for remote links) |
| Aggregated Upstreams (`upstreams`) | HTTP `"headers"` (e.g. `Authorization: Bearer ...`), TCP `"token"`, or local stdio pipes | Disabled automatically at `AHK_MCP_HUB_DEPTH >= 2` |

---

## 6. Example `oracles.json` with Context+DAG + Security 3-Lite

```json
{
  "toolProfile": "compact",
  "security": {
    "memoryLimit": "auto",
    "activeProcessLimit": 32,
    "uiRestrictions": true,
    "lockConfig": true,
    "sanitizeEnv": true,
    "lowIntegrity": false,
    "isolateRustDesktop": true,
    "maxFrameBytes": 16777216,
    "tokenFile": "C:\\secure\\ahk-serve.token"
  },
  "artifacts": {
    "maxInlineBytes": 12288,
    "maxTotalBytes": 67108864
  }
}
```

Inspect active effective policy and host telemetry at runtime via `version` -> `"security"`.

---

## 7. Memory-Only GUI & Zero-Popup Debugging (`suppress_dialogs`, `render_gui`, `gui_render`)

- **`debug_launch` defaults**: `suppress_dialogs: true` and `render_gui: false` (decoupled from `headless: true`, so even `headless: false` sessions suppress `MsgBox`, `FileSelect`, and error dialogs into `dialogs` and build top-level `Gui` + child controls in memory without rendering them). Pass `render_gui: true` only when you want automatic desktop rendering on launch (note: `debug_attach` defaults to `render_gui: true` so attaching does not hide existing app windows).
- **`gui_render` MCP tool (`list | inspect | show | hide | configure`)**:
  - `list`: enumerates script windows (`visible`, `suppressedShow`, `rect`, `dialogs`) without drawing anything.
  - `inspect`: reads child control classes, IDs, coordinates, and text directly from memory while the GUI remains hidden.
  - `show` / `hide`: renders or hides a specific `hwnd` (or all tracked script GUIs) on demand via `ShowWindowAsync(..., SW_SHOWNOACTIVATE | SW_HIDE)` without focus stealing or cross-thread breakpoint deadlocks.
  - `configure`: updates live `render_gui` and `suppress_dialogs` flags.
- **Rust `ahk` (`--headless-gui` / `--render-gui`)**: under `--debug`, `LaunchRustDebug` passes `--headless-gui` (unless `render_gui: true`) and `--auto-ok` (when `suppress_dialogs: true`). Rust `ahk-box` keeps all `Gui` + `ToolTip` state in memory and suppresses `the_gui_error` popups during debugging.
