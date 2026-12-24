# Context-Efficient Tool RAG, Artifact Store, and Declarative DAG Architecture

## 1. Goals & Motivation

As `ahk-mcp` (`bin/ahk-mcp.exe`) evolved into a 40-tool multi-oracle debugger, flight recorder, GhydraMCP bridge, and generic upstream MCP aggregator, two bottlenecks emerged in real-world LLM and multi-agent harness usage:

1. **Prompt & Context Window Bloat (Tokens)**
   - Eager MCP hosts (OpenCode, Qwen CLI, Z-Code, DSH, etc.) push every `tools/list` schema into every turn. Exposing 40 built-in tools plus dozens/hundreds of upstream tools (e.g. Ghidra, Cheat Engine) consumes **8k–40k+ tokens per turn** before any task starts.
   - Large runtime responses (`trace_read`, `profile_get`, `probe_matrix`, `ghydra_decompile`, `symbols_list`, and bulky upstream replies) can overflow context windows even when the agent only needs a single summary, hotspot, or error branch.
2. **Serial Turn Latency (Round-Trips)**
   - Workflows such as *run script -> capture crash telemetry -> rebase fault RVA -> decompile in Ghidra -> inspect xrefs -> annotate EOL comment* currently require **5–8 serial LLM inference turns** just to pipe structured fields from one tool into the next.
3. **Multi-Agent & Sub-Agent Ergonomics**
   - Sub-agents (often lighter/faster models running in parallel) benefit from spawning with a tiny core toolset (`--tool-profile compact`), exchanging compact `artifactId` handles with coordinator agents rather than passing 50–200 KB JSON blobs through chat transcripts, and invoking pre-verified DAG presets in a single tool call.

All components are designed to run natively inside `ahk-mcp.exe` (C++17 `/MT` static CRT, **zero external runtime dependencies**), preserving 100% clean-room AGPL-3.0-only + Commercial licensing and full backward compatibility with all 40 existing tools and 10 regression gates under the default `--tool-profile full` setting.

---

## 2. Unified Architecture

```text
+-----------------------------------------------------------------------------+
| Host / Coordinator / Sub-Agents (minimal prompt footprint)                  |
|   1) tool_search("decompile crash")           -> top-K tools & schemas      |
|   2) pipeline_run({ nodes: [...], select })   -> 1 turn, parallel execution |
|   3) artifact_query("art-0003", search/slice) -> targeted inspection        |
+--------------------------------------+--------------------------------------+
                                       | stdio JSON-RPC 2.0 (compact JSONL)
                                       v
+-----------------------------------------------------------------------------+
| ahk-mcp.exe (Static C++17 /MT Context & Orchestration Layer)                |
|                                                                             |
|  +-----------------------+  +--------------------+  +--------------------+  |
|  | ToolIndex             |  | ArtifactStore      |  | DagExecutor        |  |
|  | (tool_index.h/.cpp)   |  | (artifact_store.*) |  | (dag.h/.cpp)       |  |
|  | - In-memory BM25      |  | - LRU RAM cap 64MB |  | - Kahn topo sort   |  |
|  | - snake/camel split   |  | - Auto-spill >12KB |  | - Typed ${steps.*} |  |
|  | - Direct vs deferred  |  | - BM25/regex/path  |  | - Thread pool +    |  |
|  | - Optional embedUrl   |  | - Cross-agent IDs  |  |   session mutex    |  |
|  +-----------+-----------+  +---------+----------+  +---------+----------+  |
|              |                        |                       |             |
|              +------------------------+-----------------------+             |
|                                       v                                     |
|        Native ToolRegistry (40+) + RustAhkClient + GhydraClient             |
|        + Generic UpstreamManager (stdio, Streamable HTTP, TCP)              |
+-----------------------------------------------------------------------------+
```

**Core Principle:** Intermediate payloads stay in `ahk-mcp.exe` RAM during multi-step execution and large queries; only compact summaries, projected fields (`select`), and `artifactId` references cross stdio to the LLM.

---

## 3. Delivery Stages (3 Incremental Contracts)

### Stage 1 — Progressive Tool Discovery & Tool RAG (`tool_search`, `tool_call`, `--tool-profile`)

**Objective:** Shrink `tools/list` on eager harnesses without removing access to any built-in or aggregated upstream tool.

#### CLI, Env, & Config Surface
- `--tool-profile <full|compact>` (or `AHK_MCP_TOOL_PROFILE`, or `"toolProfile"` in `oracles.json`; defaults to `full`).
  - `full`: `tools/list` exposes all 40+ built-in tools plus all `"exposure": "direct"` upstream tools (always also exposing `tool_search` and `tool_call`).
  - `compact`: `tools/list` exposes only the core set (~8 tools):
    - `version`, `check`, `run`, `oracle_config`, `tool_search`, `tool_call`, `artifact_query`, `pipeline_run` (plus any explicit `"exposure": "direct"` upstream tools if requested).
    - All remaining built-in tools (DBGp, breakpoints, profiler, VEH, GhydraMCP, etc.) and `"exposure": "deferred"` upstream tools stay indexed in `ToolIndex` and remain callable via `tool_call` or `pipeline_run`—or directly by name for hosts that allow late dispatch.
- Per-upstream field in `oracles.json` / `upstream_config`:
  - `"exposure": "direct" | "deferred"` (default `"direct"` when `toolProfile == "full"`, or `"deferred"` when `toolProfile == "compact"` unless explicitly overridden).

#### Ranking Engine (`src/hub/tool_index.h`, `src/hub/tool_index.cpp`)
- **Built-in BM25 Baseline (`< 1 ms`, 0 LLM tokens, 0 external deps):**
  - Indexes tool name, namespace/upstream prefix, category tags/synonyms (e.g. `crash`/`fault`/`av`/`veh`, `decomp`/`ghidra`/`rva`, `profile`/`hotspot`/`coverage`), description, and parameter names/descriptions from `inputSchema`.
  - Tokenizes identifiers cleanly (`snake_case`, `camelCase`, `dot.notation`, `__`), supports exact/prefix matches (`debug_*`, `ghydra_*`), and updates automatically whenever `upstream_config` adds/removes/refreshes upstreams.
- **Optional Semantic Rerank (`rag.embedUrl` in `oracles.json`):**
  - Sends one WinHTTP POST to an OpenAI-compatible `/v1/embeddings` endpoint (e.g. local CUDA `http://127.0.0.1:8080/v1/embeddings`), caches catalog vectors keyed by tool-catalog hash, reranks top BM25 candidates by cosine similarity, and degrades silently to BM25 if offline or slow.

#### Tool Schemas
- `tool_search`:
  - Inputs: `query` (string, required), `upstream` (optional filter, `"builtin"` or upstream name), `limit` (integer, default `8`, max `25`), `include_schema` (boolean, default `false`).
  - Output: `{ ok, mode: "bm25"|"hybrid", totalIndexed, matches: [{ name, source, exposure, score, description, required?, params? [, inputSchema] }] }`.
- `tool_call`:
  - Inputs: `name` (string, required — either built-in tool name or `<prefix>__<tool>`), `arguments` (object, optional).
  - Behavior: dispatches identically to `tools/call`, allowing agents in `compact` mode (or hosts that cache `tools/list`) to execute any deferred tool cleanly.

#### Stage 1 Verification Contract
- **Gate 10 (`test/test_tool_rag.py`)**:
  - `--tool-profile full` exposes full baseline toolset (`>= 42` including `tool_search`, `tool_call`) and breaks zero existing suites.
  - `--tool-profile compact` limits `tools/list` to core tools (`<= 10`).
  - `tool_search` resolves built-in tools (`"hardware watchpoint"`, `"decompile crash RVA"`) and deferred upstream tools (`test/mock_mcp_server.py`) within top results, honors `include_schema`, and re-indexes on `upstream_config` `add`/`remove`.
  - `tool_call` successfully invokes deferred built-in tools (e.g. `debug_launch` / `ghydra_status`) and deferred upstream tools (`mock__add`).
  - Unreachable `rag.embedUrl` falls back transparently to BM25 without failing `tool_search`.

---

### Stage 2 — Ephemeral Artifact Store & Session RAG (`artifact_query`)

**Objective:** Cap single-response context growth by spilling bulky outputs into searchable RAM storage indexed with the Stage 1 tokenizer.

#### Design (`src/hub/artifact_store.h`, `src/hub/artifact_store.cpp`)
- Thread-safe in-memory LRU cache bounded by `maxTotalBytes` (default **64 MiB**; configurable via `oracles.json` `"artifacts"` block or `--max-inline-bytes <bytes>`).
- **Spill threshold (`max_inline_bytes`, default `12288` bytes):**
  - Any tool output serialized below threshold returns inline as before.
  - Outputs above threshold (unless the caller passes `"inline": true`) are stored in `ArtifactStore` under a monotonic handle (`art-0001`, `art-0002`, ...) and replaced by a compact spill envelope:
    ```json
    {
      "ok": true,
      "spilled": true,
      "artifactId": "art-0001",
      "tool": "trace_read",
      "totalBytes": 94210,
      "stats": { "eventCount": 1400, "topKeys": ["events", "summary"] },
      "summary": { "head": [...], "tail": [...] },
      "hint": "Use artifact_query(id='art-0001', mode='search'|'slice'|'path') to inspect details."
    }
    ```
- **Tool `artifact_query`:**
  - `id` (string, required; also supports `"list"` action/flag to enumerate live artifacts).
  - `mode`: `"stats"` (keys, array lengths, byte size), `"slice"` (`path?`, `offset`, `limit` for JSON arrays or text lines), `"path"` (JSON dot/bracket selector e.g. `crashReport.registers` or `events[0..5]`), `"search"` (`query`, optional `regex: true`, returning matched items/lines with BM25 rank + context indices).
- **Multi-Agent / Sub-Agent Handoff:**
  - Sub-agents sharing a coordinator's `ahk-mcp` hub instance pass only `"art-0007"` + short conclusion text back to the parent; the coordinator queries `artifact_query` only if deeper verification is needed.
  - Optional `--artifacts-dir <dir>` (or `persist: true` flag) writes `.json` artifacts to disk for cross-process agent sharing without cluttering git (`*.tmp` / temp dir).

#### Stage 2 Verification Contract
- **Gate 11 (`test/test_artifacts.py`)**:
  - Small outputs (`<= max_inline_bytes`) stay inline with no `spilled` wrapper.
  - Large `run(trace=true)` / `trace_read` / `mock` upstream responses spill cleanly above `--max-inline-bytes` and return `artifactId`.
  - `artifact_query` passes `stats`, `slice`, `path`, and `search` (substring, BM25, regex).
  - Per-call `inline: true` bypasses spilling; LRU eviction cleanly bounds memory when inserting > cap bytes.

---

### Stage 3 — Declarative DAG Executor (`pipeline_run` + Presets)

**Objective:** Replace multi-turn tool chains with a single-turn, parallelizable, projection-filtered execution graph spanning built-ins and upstreams.

#### Design (`src/hub/dag.h`, `src/hub/dag.cpp`)
- **Node schema:**
  ```json
  {
    "id": "decomp",
    "tool": "ghydra_decompile",
    "args": {
      "target": "${steps.run.crashReport.faultLocation.va}",
      "runtime_base": "${steps.run.crashReport.moduleBase}"
    },
    "depends_on": ["run"],
    "when": "${steps.run.died} == true",
    "on_error": "continue",
    "timeout_ms": 15000
  }
  ```
- **Static Validation (Pre-Flight):**
  - Kahn's topological sort rejects cycles, duplicate node IDs, and references to unknown steps before executing any node.
  - Enforces hard safety bounds (`max_nodes <= 32`, `max_concurrency <= 8`, default `4`). No loops, recursion, or arbitrary script expressions.
  - Automatically adds implicit `depends_on` edges for any `${steps.<id>....}` reference found inside `args` or `when`.
- **Typed Interpolation & Safe Conditionals:**
  - Exact string `"${steps.a.crashReport}"` substitutes the underlying JSON `Value` (`Object`, `Array`, `Number`, `Bool`) without stringification—allowing direct object handoff (e.g. `run.crashReport` -> `ghydra_sync_crash.crash_report`).
  - Embedded references (`"fault at ${steps.run.code}"`) coerce to UTF-8 string.
  - Preset inputs substitute via `${vars.<name>}`.
  - `when` supports strictly: `<ref>`, `!<ref>`, `<ref> == <lit>`, `<ref> != <lit>`, `exists(<ref>)`. Unsatisfied conditions mark the node `"status": "skipped"` without failing downstream `on_error: "continue"` consumers.
- **Thread-Safe Parallel Execution:**
  - Independent ready nodes run concurrently in a bounded worker pool.
  - Built-in DBGp `session_id` safety: nodes targeting the same `session_id` are automatically serialized per-session inside the scheduler.
  - `OracleRouter` guards concurrent config reads (`Resolve`, `All`) vs live `oracle_config` mutations with `std::shared_mutex`.
  - Enforces per-node `timeout_ms` and pipeline-wide `timeout_ms` with cancellation propagation.
- **Output Projection (`return_nodes`, `select`) & Integration with `ArtifactStore`:**
  - By default returns all leaf nodes; when `return_nodes` is specified, intermediate nodes remain only in DAG execution memory (or optionally spill to `ArtifactStore` if `"save_artifacts": true`).
  - `select` projects only requested fields per node ID (`"run": ["ok", "died", "code", "crashReport.faultLocation"]`), typically cutting return token size by **70–90%**.
- **Reusable Presets (`"pipelines"` in `oracles.json`):**
  - Define parameterized pipelines in config (e.g. `"triage_crash"`, `"parity_check"`) and invoke via `pipeline_run({ "preset": "triage_crash", "vars": { "source": "..." } })`.

#### Stage 3 Verification Contract
- **Gate 12 (`test/test_dag.py`)**:
  - Cycle detection & unknown `${steps.missing}` rejection via topological sort before any side effects.
  - Typed object interpolation (`run` crashReport -> mock `ghydra_sync_crash` or upstream `mock__add`).
  - Conditional `when` skipping (`status: "skipped"`) vs `on_error: "fail" | "continue"`.
  - True parallel execution speedup (e.g. 3 independent `mock__slow(300)` nodes complete in `< 600 ms`).
  - Same-`session_id` serialization without DBGp race errors.
  - `return_nodes` + `select` projection trimming + `pipelines` preset execution from `oracles.json`.

---

## 4. Unified Configuration Schema (`oracles.json`)

```json
{
  "toolProfile": "compact",
  "rag": {
    "mode": "bm25",
    "embedUrl": "http://127.0.0.1:8080/v1/embeddings",
    "embedModel": "text-embedding-local",
    "topK": 8
  },
  "artifacts": {
    "maxInlineBytes": 12288,
    "maxTotalBytes": 67108864
  },
  "oracles": {
    "v2": { "path": "C:\\...\\AutoHotkey64.exe", "sha256": "..." }
  },
  "upstreams": {
    "ghydra": {
      "command": "...",
      "exposure": "deferred"
    },
    "ahkrs": {
      "tcp": "127.0.0.1:7739",
      "token": "...",
      "exposure": "direct"
    }
  },
  "pipelines": {
    "parity_check": {
      "nodes": [
        { "id": "v2",   "tool": "check", "args": { "source": "${vars.source}", "interpreter": "v2.1" } },
        { "id": "rust", "tool": "check", "args": { "source": "${vars.source}", "interpreter": "rust-v2.1" } }
      ],
      "return_nodes": ["v2", "rust"],
      "select": {
        "v2":   ["ok", "error", "line"],
        "rust": ["ok", "error", "line"]
      }
    }
  }
}
```

---

## 5. Non-Goals & Invariants

- **No embedded vector DB / ONNX runtime inside `ahk-mcp.exe`:** keeps the static `/MT` executable lightweight (~1 MB, zero DLL dependencies). Semantic embeddings stay opt-in over WinHTTP.
- **No Turing-complete DAG DSL:** `pipeline_run` strictly forbids loops, arbitrary eval, and unbounded fan-out (`<= 32` nodes); open-ended exploration remains the caller agent's responsibility.
- **Zero-regression default:** without `--tool-profile compact` and with outputs below `maxInlineBytes`, existing MCP clients observe identical behavior across all 40 existing tools and all 10 regression gates (`test/run.py`).
- **Clean-room AGPL-3.0-only invariant:** all indexing, storage, and scheduling code remains 100% clean-room C++17 with zero GPL-2.0 source or binary redistribution.
