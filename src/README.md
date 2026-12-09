# src

## Overview
C++17 native implementation of `ahk-mcp`, partitioned into four subsystems compiled into `bin/ahk-mcp.exe` (x64), `bin/ahk-mcp-launch-{x64|x86}.exe`, and `bin/ahk-mcp-agent-{x64|x86}.dll`. Cross-process control separates the out-of-process MCP/DBGp/GhydraMCP hub from architecture-matched launchers/attachers and in-process AutoHotkey runtime hooks, sharing Win32 isolation, IPC framing, JSON, encoding, error parsing, and PE utilities.

## Subdirectories & Boundaries
- `common`: [./common/README.md](./common/README.md) - Shared Win32 desktop/Job isolation (`isolation`), UTF-8/CP_ACP encoding and Win32 quoting (`enc`), AHK `ErrorStdOut`/dialog parsing (`errparse`), length-prefixed overlapped named-pipe IPC (`ipc`), JSON parser/serializer (`json`), and PE/SHA-256 inspection (`pe`).
- `hub`: [./hub/README.md](./hub/README.md) - Out-of-process MCP JSON-RPC 2.0 stdio server (`ahk-mcp.exe`) hosting `OracleRouter`, `SessionManager`, loopback `DbgpServer`, optional WinHTTP `GhydraClient`, direct `RustAhkClient` MCP bridge, generic `UpstreamManager` MCP aggregator (stdio / Streamable HTTP / TCP), `ToolIndex` BM25/semantic RAG, LRU `ArtifactStore`, parallel `DagExecutor`, and 44 built-in `ToolRegistry` handlers.
- `launcher`: [./launcher/README.md](./launcher/README.md) - Architecture-matched launch/attach executables (`ahk-mcp-launch-{x64|x86}.exe`) reading JSON specs, spawning suspended or opening live targets, loading `ahk-mcp-agent-{x64|x86}.dll`, and invoking `Start`.
- `agent`: [./agent/README.md](./agent/README.md) - In-process target DLL (`ahk-mcp-agent-{x64|x86}.dll`) executing 3-tier layout discovery, IAT dialog/exit shielding, clean-room x86/x64 inline hooks (`PreExecLine` + x64 `PreThrow`), lock-free trace ring, call-edge & inclusive QPC profiler, Enter+Exit Win32/COM IAT tracing, safepoint COM/`eval` execution, `modules_list`/`memory_read` inspection, live DBGp attach, and VEH crash/watchpoint telemetry.
