# MCP Interoperability with Rust `ahk`

## Direct Answer & Topology

- **Can they communicate through MCP today via an MCP host, IDE agent, or harness? Yes, out of the box.** Both `ahk-mcp` (`ahk-mcp.exe`) and the sibling Rust `ahk` project (`ahk --mcp` / `ahk --serve`) implement newline-delimited JSON-RPC 2.0 MCP servers sharing protocol version `2025-03-26`, core JSON-RPC methods (`initialize`, `ping`, `tools/list`, `tools/call`), and `result.content[0].text` JSON tool envelopes. An MCP host, LLM agent, or Python/CI harness can connect to both servers side by side for differential testing (`check`/`run`), parity validation, and combined debugging.
- **Direct Hub-to-Rust MCP Client & DBGp (Built-in):** `ahk-mcp.exe` embeds `hub::RustAhkClient` (`src/hub/rust_ahk_client.cpp`), auto-discovering `..\ahk\target\release\ahk.exe` (or `--rust-ahk`, `--rust-ahk-tcp` + `--rust-ahk-token`, `AHK_MCP_RUST_AHK`, `AHK_MCP_RUST_TCP`). This enables virtual Rust interpreters (`"rust-v1"`, `"rust-v2"`, `"rust-v2.1"`, `"rust-h1"`, `"rust-h2"`, `"rust-ks"`, `"rust-ks20"`, `"rust-au3"`) directly inside `check`, `run` (with structured `trace: true` & `profile`), line-by-line `diff_trace`, batch `probe_matrix`, `rust_ahk_surface`, and interactive DBGp `debug_launch` (`ahk.exe --debug=127.0.0.1:<port>`).
- **Peer Rust-to-Hub Reference Delegation (`AHK_REFERENCE_MCP`):** Setting `AHK_REFERENCE_MCP` to the path of `ahk-mcp.exe` causes Rust `ahk`'s `v1` and `diff` MCP tools (`crates/ahk-cli/src/v1ref.rs`) to delegate reference runs to `ahk-mcp.exe` over stdio MCP (`initialize` -> `tools/call` `run`) — preventing `MsgBox` desktop hangs via `ahk-mcp.exe`'s isolated Win32 desktop + IAT dialog shield and covering `v1`, `v2`, `v2.1`, `h-v1`, and `h-v2`. When unset, `ahk` keeps its direct `AHK_V1` fallback.
- **Do NOT load `ahk-mcp-agent.dll` into Rust `ahk.exe`:** `ahk-mcp-agent-{x64|x86}.dll` hooks C++ AutoHotkey engine internals (`Debugger::PreExecLine`, DBGp command tables, `g_script`, `Line` structs) discovered via `profiles/*.json` and XRef scanning. Rust `ahk` is a native Rust runtime with its own built-in MCP server (`--mcp` / `--serve`), per-run `TraceRecorder`, and native DBGp client (`--debug` / `/Debug`), so communicate with it via MCP and DBGp rather than loading a DLL.

```text
+-------------------------------------------------------------------------+
| MCP Host / IDE / Agent / Differential Test Harness (JSON-RPC 2.0)      |
+------------------------+------------------------------+-----------------+
                         |                              |
         stdio (JSONL)   |                              | stdio (--mcp) or TCP+token (--serve)
                         v                              v
+----------------------------------------+   +----------------------------------------+
| ahk-mcp.exe (ahk-mcp)                  |   | ahk.exe (Rust clean-room AHK)          |
| - 73 tools + upstream aggregator       |<->| - 7 tools (check/run/surface/symbols/  |
| - Isolated Win32 Desktop + IAT Shield  |   |   v1/diff/artifact_query)              |
| - Direct RustAhkClient MCP bridge      |   | - Posture: AHK_MCP_DIALOGS/TIMEOUT     |
+--------------------+-------------------+   +----------------------------------------+
                     |
     Named Pipe IPC + Loopback DBGp (127.0.0.1:0)
                     v
+----------------------------------------+
| External User-Supplied GPLv2 Binaries  |
| (AutoHotkey v1.1, v2.0, v2.1, AHK_H)   |
+----------------------------------------+
```

---

## License & Clean-Room Boundary

- **`ahk-mcp`** (`AGPL-3.0-only` + Commercial) and sibling **Rust `ahk`** (`AGPL-3.0-only` + Commercial) are clean-room implementations communicating purely across standard MCP JSON-RPC 2.0 stdio/TCP boundaries.
- **Vanilla AutoHotkey** (`v1.1`, `v2.0`, `v2.1-alpha`) and **`AutoHotkey_H`** (`v1`, `v2`) remain **GPL-2.0-only** user-supplied external runtimes. `ahk-mcp` redistributes zero AutoHotkey source files or binaries; `OracleRouter::LoadProfiles` verifies user-supplied executables against factual PE metadata and SHA-256 digests stored in `profiles/*.json` (`LICENSE`, `NOTICE`).

---

## Protocol, Transport & Schema Comparison Matrix

| Dimension | `ahk-mcp` (`ahk-mcp.exe`) | Rust `ahk` (`ahk --mcp` / `ahk --serve`) |
|---|---|---|
| **Stdio launch** | `ahk-mcp.exe` (directly enters stdio MCP loop; **no `--mcp` flag**) | `ahk --mcp` (or `ahk --dialect=<d> --debug=127.0.0.1:<port> script.ahk` for DBGp) |
| **CLI options** | `--config <path>`, `--oracle <name=path>`, `--hash <name=sha256>`, `--upstream <name=spec>`, `--profiles-dir <dir>`, `--ghydra-url <url>`, `--rust-ahk <exe>`, `--rust-ahk-tcp <host:port>`, `--rust-ahk-token <tok>` | `--mcp`, `--serve[=addr]` (default `127.0.0.1:7739`), `--dialect=<d>`, `--debug=<host:port>` / `/Debug=<host:port>`, `--auto-ok` |
| **Network transport** | Stdio MCP server; outbound WinHTTP client (`GhydraClient`), TCP/stdio MCP client (`RustAhkClient`), loopback `DbgpServer` | Optional TCP `--serve` (`AHK_MCP_TOKEN`), loopback DBGp TCP client (`--debug`), optional `AHK_REFERENCE_MCP` stdio MCP delegation |
| **MCP `protocolVersion`** | `2025-03-26` | Negotiates client request against `2025-06-18`, `2025-03-26`, `2024-11-05` |
| **JSON-RPC methods** | `initialize`, `ping`, `tools/list`, `tools/call` | `initialize`, `ping`, `tools/list`, `tools/call` |
| **Exposed tools (count)** | **73 built-in** (9 in `compact` profile, + aggregated `<prefix>__<tool>` upstream tools): routing & config (`version`, `oracle_config`, `check`, `run`, `probe_matrix`), context RAG/artifacts/DAG (`tool_search`, `tool_call`, `artifact_query`, `pipeline_run`), upstream aggregation (`upstream_config`, `upstream_call`), DBGp debug/attach (`debug_*`, `breakpoint_*`, `stack_get`, `vars_get`, `var_set`), tracer/profiler/timeline (`trace_*`, `profile_get`, `timeline_read`, `key_history`), live inspect/GUI/memory/COM (`symbols_list`, `runtime_inspect`, `gui_render`, `modules_list`, `memory_read`, `eval`, `call`, `autoitx`), UIA/LSP/docs/libraries/files/ops (`uia_*`, `navigate`, `doc_search`, `library_*`, `file_*`, `active_file`, `vscode_*`, `watch_validate`, `tool_settings`, `analytics`), hardware watchpoints, diff & Rust bridge (`watchpoint_*`, `diff_trace`, `rust_ahk_surface`), GhydraMCP (`ghydra_*`) | **7**: `check`, `run` (supports `trace`, `trace_capacity`, `path`, `inline`), `surface`, `symbols`, `v1`, `diff`, `artifact_query` |
| **Dialect selector** | `interpreter`: `auto`, `v1`, `v1-x86`, `v2`, `v2-x86`, `v2.1`, `v2.1-x86`, `h-v1`, `h-v1-x86`, `h-v2`, `h-v2-x86`, `autoit`, `autoit-x86`, `autoitx`, `autoitx-x86`, `keysharp`, `rust-v1`, `rust-v2`, `rust-v2.1`, `rust-h1`, `rust-h2`, `rust-ks`, `rust-ks20`, `rust-au3`, or exe path | `dialect`: `v1`, `v2`, `v2.1`, `h1`, `h2`, `ks`, `ks20`, `au3` (optional; falls back to `#Requires` or `v2`) |
| **Script input & rejected args** | Accepts `source` or `file`, plus optional `cwd`, `env`, `args`, `stdin`, `timeout_ms`, `trace`, `trace_capacity`, `win32_categories` | Accepts inline `source` (plus optional `path` for `#Include`/`A_LineFile`, `dialect`, `args`, `trace`, `trace_capacity`, `inline` on `run`); explicitly rejects `auto_ok` and `timeout` with JSON-RPC `-32602` |
| **Dialog & timeout posture** | Per-call `timeout_ms` + isolated Win32 desktop (`ahk-mcp-os` / `ahk-mcp-dbg`) + IAT dialog suppression (`MessageBox*`, `DialogBox*`, `TaskDialogIndirect`) | Process-wide server posture read once from `AHK_MCP_DIALOGS` (`wait` vs auto-dismiss) and `AHK_MCP_TIMEOUT` (default `10` s) |
| **Tool response envelope** | `result.content[0].text` (JSON string) and optional `result.isError` | `result.content[0].text` (JSON string), `result.structuredContent` (JSON object), and `result.isError` |
| **Vanilla binary handling** | Inspects PE metadata, verifies SHA-256 against `profiles/*.json` (`checksumMatched`, `isLatestChecksum`, `latestChecksums`), installs clean-room hooks | `v1`/`diff` spawn `AHK_V1` (default `C:\Program Files\AutoHotkey\v1.1.37.02\AutoHotkeyU64.exe`) directly with `#ErrorStdOut` (modal dialogs can still block on `v1`) |

### Key Gotchas When Calling Both Servers
1. **Do not pass `auto_ok` or `timeout` to Rust `ahk`**: `crates/ahk-cli/src/mcp.rs` records those two keys in `taken_away` and fails the call with JSON-RPC error `-32602` (`Invalid params`) so callers cannot silently override server posture (`path` is accepted purely to anchor `#Include` resolution and `A_LineFile` alongside inline `source`).
2. **`interpreter` vs. `dialect`**: `ahk-mcp` names targets via `interpreter` (`"v1"`, `"v2"`, `"v2.1"`, `"h-v2"`, `"autoit"`, `"keysharp"`, `"rust-au3"`, etc.), whereas Rust `ahk` uses `dialect` (`"v1"`, `"v2"`, `"v2.1"`, `"h1"`, `"h2"`, `"ks"`, `"ks20"`, `"au3"`).
3. **Zero `--mcp` flag on `ahk-mcp.exe`**: `ahk-mcp.exe` is exclusively an MCP server and expects `--config`, `--oracle`, `--hash`, `--upstream`, `--profiles-dir`, `--ghydra-url`, `--rust-ahk`, `--rust-ahk-tcp`, or `--rust-ahk-token` only.
4. **Solving Rust `ahk`'s `v1` modal-dialog limit**: As noted in `../ahk/docs/mcp.md`, Rust `ahk`'s built-in `v1` tool opens a real desktop dialog if a v1 script invokes `MsgBox`. Routing the vanilla reference run through `ahk-mcp` runs unmodified AutoHotkey inside an isolated Win32 desktop with synchronous IAT dialog capture (`dialogs` array in `run` result).
5. **Rust `ahk` as a generic upstream**: besides the dedicated `RustAhkClient` bridge (`rust-v2` interpreters, `diff_trace`, `probe_matrix`), Rust `ahk` can also be aggregated verbatim with `{"upstreams": {"ahkrs": {"command": "...\\ahk.exe", "args": ["--mcp"]}}}` (or `{"tcp": "127.0.0.1:7739", "token": "..."}` for `--serve`), exposing `ahkrs__check`, `ahkrs__run`, `ahkrs__surface`, `ahkrs__v1`, `ahkrs__diff` through a single host connection.

---

## Ready-to-Use Integration Examples

### 1. MCP Host Configuration (`mcpServers`)

Configure both servers in an IDE/agent MCP config so the assistant can query Rust `ahk` (`surface`, `check`, `run`) and instrument vanilla AutoHotkey (`ahk-mcp`) in the same session:

```json
{
  "mcpServers": {
    "ahk-rust": {
      "command": "C:\\path\\to\\ahk-project\\ahk\\target\\release\\ahk.exe",
      "args": ["--mcp"],
      "env": {
        "AHK_MCP_DIALOGS": "auto",
        "AHK_MCP_TIMEOUT": "10"
      }
    },
    "ahk-mcp": {
      "command": "C:\\path\\to\\ahk-project\\ahk-mcp\\bin\\ahk-mcp.exe",
      "args": [
        "--profiles-dir",
        "C:\\path\\to\\ahk-project\\ahk-mcp\\profiles"
      ]
    }
  }
}
```

> **Note:** On Windows GUI hosts without a patched `ahk-headless` binary, `ahk-mcp` replaces `ahk-headless` using unmodified upstream AutoHotkey interpreters while preserving full non-redistribution compliance.

### 2. Python Dual-MCP Differential Harness (Stdio + Optional TCP `--serve`)

The harness below negotiates `initialize` (`protocolVersion: "2025-03-26"`), verifies official vanilla binary checksums via `version`, and runs `check`/`run` side by side across Rust `ahk` and `ahk-mcp`:

```python
import json
import os
import socket
import subprocess


class StdioMcpClient:
    def __init__(self, argv, env=None):
        merged_env = os.environ.copy()
        if env:
            merged_env.update(env)
        self.proc = subprocess.Popen(
            argv,
            stdin=subprocess.PIPE,
            stdout=subprocess.PIPE,
            stderr=subprocess.PIPE,
            env=merged_env,
        )
        self.seq = 0

    def rpc(self, method, params=None):
        self.seq += 1
        req = {"jsonrpc": "2.0", "id": self.seq, "method": method}
        if params is not None:
            req["params"] = params
        self.proc.stdin.write((json.dumps(req) + "\n").encode("utf-8"))
        self.proc.stdin.flush()
        line = self.proc.stdout.readline()
        if not line:
            raise RuntimeError("MCP server closed stdout")
        return json.loads(line.decode("utf-8", "replace"))

    def initialize(self):
        return self.rpc("initialize", {"protocolVersion": "2025-03-26"})

    def call_tool(self, name, arguments):
        resp = self.rpc("tools/call", {"name": name, "arguments": arguments})
        if "error" in resp:
            return {"rpc_error": resp["error"]}
        return json.loads(resp["result"]["content"][0]["text"])

    def close(self):
        self.proc.stdin.close()
        self.proc.wait(timeout=10)


class RustAhkTcpClient:
    """Optional client for `AHK_MCP_TOKEN=<secret> ahk --serve=127.0.0.1:7739`."""

    def __init__(self, host, port, token):
        self.sock = socket.create_connection((host, port), timeout=10)
        self.f = self.sock.makefile("rwb")
        self.f.write((json.dumps({"token": token}) + "\n").encode("utf-8"))
        self.f.flush()
        auth = json.loads(self.f.readline().decode("utf-8"))
        if not auth.get("ok"):
            raise RuntimeError(f"Rust ahk --serve auth failed: {auth}")
        self.seq = 0

    def call_tool(self, name, arguments):
        self.seq += 1
        req = {
            "jsonrpc": "2.0",
            "id": self.seq,
            "method": "tools/call",
            "params": {"name": name, "arguments": arguments},
        }
        self.f.write((json.dumps(req) + "\n").encode("utf-8"))
        self.f.flush()
        resp = json.loads(self.f.readline().decode("utf-8"))
        return json.loads(resp["result"]["content"][0]["text"])

    def close(self):
        self.f.close()
        self.sock.close()


rust = StdioMcpClient(
    [r"C:\path\to\ahk-project\ahk\target\release\ahk.exe", "--mcp"],
    env={"AHK_MCP_DIALOGS": "auto", "AHK_MCP_TIMEOUT": "10"},
)
inj = StdioMcpClient(
    [r"C:\path\to\ahk-project\ahk-mcp\bin\ahk-mcp.exe"]
)

try:
    rust.initialize()
    inj.initialize()

    ver = inj.call_tool("version", {"interpreter": "v2.1"})
    print("Vanilla v2.1 checksum matched:", ver.get("checksumMatched"), "latest:", ver.get("isLatestChecksum"))

    script = '#NoTrayIcon\nx := 10 + 32\nFileAppend(x, "*")\n'
    r_rust = rust.call_tool("run", {"source": script, "dialect": "v2.1"})
    r_inj = inj.call_tool("run", {"source": script, "interpreter": "v2.1", "trace": True})
    print("Rust ahk:", r_rust)
    print("Launcher:", {"ok": r_inj.get("ok"), "output": r_inj.get("output"), "trace": r_inj.get("trace")})
finally:
    rust.close()
    inj.close()
```

---

## Recommended Complementary Debugging Workflow

| Task | Recommended MCP Server & Tools |
|---|---|
| Inspect Rust dialect language surface (`value`, `refusal`, `pending`) | Rust `ahk`: `surface` |
| Fast clean-room parse / unit execution / statement trace | Rust `ahk`: `check`, `run` |
| Official GPLv2 vanilla oracle check & SHA-256 verification (no patching/redistribution) | `ahk-mcp`: `version`, `check`, `run` |
| Cross-engine parity diffing (Rust `ahk` vs. official vanilla `v1`/`v2`/`v2.1`) | Host calls `check`/`run` on both servers side by side |
| Cross-oracle vanilla diffing (`v2` vs `v2.1`, `v2.1` vs `h-v2`) | `ahk-mcp`: `diff_trace` |
| Interactive DBGp stepping, breakpoints, logpoints, live `eval`/`call`, attach | `ahk-mcp`: `debug_launch`, `debug_attach`, `breakpoint_set`, `debug_step`, `eval`, `call` |
| 100k+ line flight recorder, QPC profiler hotspots, Win32 IAT tracing | `ahk-mcp`: `trace_control`, `trace_read`, `profile_get` |
| Hardware data watchpoints (`DR0`–`DR3`), native crash telemetry, Ghidra sync | `ahk-mcp`: `watchpoint_set`, `ghydra_sync_crash`, `ghydra_decompile` |

---

## Bidirectional Integration Summary

- **Hub -> Rust (`RustAhkClient` & `LaunchRustDebug`)**: `ahk-mcp.exe` calls Rust `ahk` over MCP for `check`, `run` (`trace: true` + `profile`), `surface` (`rust_ahk_surface`), line-by-line `diff_trace`, and batch `probe_matrix`, and launches `ahk.exe --debug=127.0.0.1:<port>` directly for interactive DBGp debugging (`debug_launch`, `breakpoint_*`, `debug_continue`, `debug_step`, `stack_get`, `vars_get`, `var_set`).
- **Rust -> Hub (`AHK_REFERENCE_MCP`)**: Setting `AHK_REFERENCE_MCP=<path-to-ahk-mcp.exe>` lets Rust `ahk`'s own `v1` and `diff` MCP tools execute external GPL-2.0 reference binaries (`v1`, `v2`, `v2.1`, `h-v1`, `h-v2`) inside `ahk-mcp.exe`'s isolated desktop without modal dialogs.

---

## Security 3-Lite & Authentication

See [./security-3-lite.md](./security-3-lite.md) and [`../ahk/docs/mcp.md`](../../ahk/docs/mcp.md) for the complete hardening reference across both servers:

- **Stdio (`ahk --mcp` / `ahk-mcp.exe`)**: Authenticated by private OS process/pipe ownership (`PROC_THREAD_ATTRIBUTE_HANDLE_LIST`). In `ahk-mcp.exe`, spawn the Rust binary inside an isolated Win32 desktop + elastic Job Object (`--mem-limit auto`), strip secret env vars (`--no-sanitize-env` to opt out), and optionally pin `--rust-ahk-sha256 <hex>` or add `--low-integrity` (`S-1-16-4096`).
- **TCP (`ahk --serve` <-> `--rust-ahk-tcp`)**: Requires a shared secret loaded via `AHK_MCP_TOKEN_FILE` / `--token-file` (preferred) or `AHK_MCP_TOKEN` / `--rust-ahk-token`. The server scrubs `AHK_MCP_TOKEN` at startup (`remove_var`), rejects non-loopback binds without `AHK_MCP_ALLOW_REMOTE=1`, and validates the first-line `{"token":"<secret>"}` handshake (5 s timeout, 64 KiB cap, constant-time XOR comparison, 250 ms failure backoff).
- **`#Include` confinement in Rust `ahk`**: `mcp.rs` locks `IncludePolicy` once per process (default `ConfineTo(cwd)`, overridable with `AHK_MCP_NO_INCLUDE=1`, `AHK_MCP_INCLUDE_ROOT=<dir>`, or `AHK_MCP_ALLOW_ANY_INCLUDE=1`).
