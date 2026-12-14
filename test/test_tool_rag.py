"""Gate 10 tests: Progressive Tool Discovery, --tool-profile compact/full,
per-upstream exposure, BM25 Tool RAG, tool_call dispatch, and semantic rerank fallback."""
import http.server
import json
import os
import shutil
import sys
import tempfile
import threading

HERE = os.path.dirname(os.path.abspath(__file__))
ROOT = os.path.dirname(HERE)
MOCK = os.path.join(HERE, "mock_mcp_server.py")
sys.path.insert(0, HERE)
from test_upstream import AggClient  # noqa: E402


class MockEmbedState:
    def __init__(self):
        self.calls = 0


def make_embed_handler(state: MockEmbedState):
    def embed_text(text):
        low = text.lower()
        # 4-dim toy semantic vector: [watchpoint/hw, ghydra/decomp, debug/stack, upstream/math]
        v = [
            1.0 if any(w in low for w in ("watchpoint", "hardware", "dr0", "memory write")) else 0.0,
            1.0 if any(w in low for w in ("decompile", "ghydra", "rva", "crash", "disasm")) else 0.0,
            1.0 if any(w in low for w in ("debug", "breakpoint", "stack", "step")) else 0.0,
            1.0 if any(w in low for w in ("add", "sum", "mock", "echo", "numbers")) else 0.0,
        ]
        # Give a tiny non-zero baseline so vectors are never zero
        return [x + 0.01 for x in v]

    class Handler(http.server.BaseHTTPRequestHandler):
        protocol_version = "HTTP/1.1"

        def log_message(self, *args):
            pass

        def do_POST(self):
            self.close_connection = True
            if self.path != "/v1/embeddings":
                self.send_response(404)
                self.send_header("Content-Length", "0")
                self.send_header("Connection", "close")
                self.end_headers()
                self.wfile.flush()
                return
            length = int(self.headers.get("Content-Length", "0") or "0")
            body = self.rfile.read(length).decode("utf-8", "replace")
            req = json.loads(body)
            inputs = req.get("input", [])
            if isinstance(inputs, str):
                inputs = [inputs]
            state.calls += 1
            data = [{"object": "embedding", "index": i, "embedding": embed_text(t)} for i, t in enumerate(inputs)]
            raw = json.dumps({"object": "list", "data": data}).encode("utf-8")
            self.send_response(200)
            self.send_header("Content-Type", "application/json")
            self.send_header("Content-Length", str(len(raw)))
            self.send_header("Connection", "close")
            self.end_headers()
            self.wfile.write(raw)
            self.wfile.flush()

    return Handler


def main():
    failures = 0

    def check(name, cond, detail=""):
        nonlocal failures
        if cond:
            print(f"PASS  {name}")
        else:
            failures += 1
            print(f"FAIL  {name}: {detail}")

    tmp = tempfile.mkdtemp(prefix="ahk-tool-rag-")
    empty_cfg = os.path.join(tmp, "empty.json")
    with open(empty_cfg, "w", encoding="utf-8") as f:
        json.dump({}, f)

    stdio_deferred = {
        "command": sys.executable,
        "args": ["-I", "-u", MOCK, "--mode", "stdio"],
        "exposure": "deferred",
        "timeoutMs": 20000,
    }
    stdio_direct = {
        "command": sys.executable,
        "args": ["-I", "-u", MOCK, "--mode", "stdio"],
        "exposure": "direct",
        "timeoutMs": 20000,
    }

    try:
        # 1. --tool-profile full exposes all 45 built-in tools
        c_full = AggClient(["--config", empty_cfg, "--tool-profile", "full"])
        try:
            names, _ = c_full.tool_names()
            check("--tool-profile full exposes >= 42 built-ins (50)",
                  len(names) == 50 and {"tool_search", "tool_call", "artifact_query", "pipeline_run", "gui_render", "key_history", "debug_processes", "timeline_read", "trace_export", "debug_ui"}.issubset(names),
                  f"count={len(names)}")
        finally:
            c_full.close()

        # 2. --tool-profile compact limits tools/list to core set (8 tools <= 10) + respects direct/deferred upstreams
        compact_cfg = os.path.join(tmp, "compact.json")
        with open(compact_cfg, "w", encoding="utf-8") as f:
            json.dump({
                "toolProfile": "compact",
                "rag": {
                    "mode": "auto",
                    "embedUrl": "http://127.0.0.1:19998/v1/embeddings",
                    "timeoutMs": 300,
                    "topK": 8,
                },
                "upstreams": {
                    "mock": stdio_deferred,
                    "dirmock": stdio_direct,
                },
            }, f, indent=2)

        c = AggClient(["--config", compact_cfg])
        try:
            names, _ = c.tool_names()
            core_expected = {"version", "check", "run", "oracle_config", "tool_search", "tool_call", "artifact_query", "pipeline_run", "key_history"}
            non_dirmock = [n for n in names if not n.startswith("dirmock__")]
            check("compact profile exposes core <= 10 built-ins and respects direct vs deferred upstreams",
                  set(non_dirmock) == core_expected
                  and len(non_dirmock) <= 10
                  and not any(n.startswith("mock__") for n in names)
                  and "dirmock__echo" in names,
                  f"names={names}")

            # 3. tool_search resolves built-in & deferred upstream tools + falls back to BM25 when embedUrl is offline
            s_wp = c.tool("tool_search", {"query": "hardware watchpoint", "include_schema": False})
            wp_names = [m["name"] for m in s_wp.get("matches", [])]
            check("tool_search finds hardware watchpoint & degrades unreachable embedUrl to bm25",
                  s_wp.get("ok") is True and s_wp.get("mode") == "bm25"
                  and s_wp.get("totalIndexed", 0) >= 58
                  and "watchpoint_set" in wp_names[:3]
                  and all("inputSchema" not in m for m in s_wp.get("matches", [])),
                  repr(s_wp))

            s_gh = c.tool("tool_search", {"query": "decompile crash RVA", "include_schema": True})
            gh_matches = s_gh.get("matches", [])
            gh_names = [m["name"] for m in gh_matches]
            gh_decomp = next((m for m in gh_matches if m["name"] == "ghydra_decompile"), {})
            check("tool_search finds ghydra decompile/sync_crash & honors include_schema=true",
                  s_gh.get("ok") is True
                  and ("ghydra_decompile" in gh_names[:4] or "ghydra_sync_crash" in gh_names[:4])
                  and all("inputSchema" in m for m in gh_matches)
                  and "properties" in gh_decomp.get("inputSchema", {}),
                  repr(gh_matches))

            s_wild = c.tool("tool_search", {"query": "ghydra_*", "upstream": "builtin", "limit": 4})
            wild_names = [m["name"] for m in s_wild.get("matches", [])]
            check("tool_search wildcard ghydra_* + upstream='builtin' + limit=4",
                  s_wild.get("ok") is True and len(wild_names) <= 4
                  and all(n.startswith("ghydra_") for n in wild_names),
                  repr(wild_names))

            s_up = c.tool("tool_search", {"query": "add two numbers", "upstream": "mock"})
            up_names = [m["name"] for m in s_up.get("matches", [])]
            up_exposures = {m["name"]: m["exposure"] for m in s_up.get("matches", [])}
            check("tool_search finds deferred upstream mock__add",
                  s_up.get("ok") is True and "mock__add" in up_names and up_exposures.get("mock__add") == "deferred",
                  repr(s_up))

            # 4. Dynamic re-indexing when upstream_config adds/removes an upstream
            c.tool("tool_call", {
                "name": "upstream_config",
                "arguments": {
                    "action": "add",
                    "name": "dyn",
                    "exposure": "deferred",
                    "command": sys.executable,
                    "args": ["-I", "-u", MOCK, "--mode", "stdio"],
                },
            })
            s_dyn1 = c.tool("tool_search", {"query": "echo", "upstream": "dyn"})
            c.tool("tool_call", {
                "name": "upstream_config",
                "arguments": {"action": "remove", "name": "dyn"},
            })
            s_dyn2 = c.tool("tool_search", {"query": "echo", "upstream": "dyn"})
            check("tool_search re-indexes on upstream_config add/remove",
                  any(m["name"] == "dyn__echo" for m in s_dyn1.get("matches", []))
                  and len(s_dyn2.get("matches", [])) == 0,
                  repr((s_dyn1, s_dyn2)))

            # 5. tool_call invokes deferred built-ins and deferred upstreams
            gs = c.tool("tool_call", {"name": "ghydra_status", "arguments": {}})
            dl = c.tool("tool_call", {
                "name": "debug_launch",
                "arguments": {"source": "#NoTrayIcon\nx := 123\nFileAppend(x, \"*\")\n", "interpreter": "v2.1", "stop_on_entry": True},
            })
            sid = dl.get("sessionId", "")
            dt = c.tool("tool_call", {"name": "debug_terminate", "arguments": {"session_id": sid}}) if sid else {}
            madd = c.tool("tool_call", {"name": "mock__add", "arguments": {"a": 19, "b": 23}})
            check("tool_call invokes deferred built-in and deferred upstream tools",
                  gs.get("ok") is True and "connected" in gs
                  and dl.get("ok") is True and dt.get("ok") is True
                  and madd.get("ok") is True and madd.get("structuredContent") == {"sum": 42},
                  repr((gs, dl, dt, madd)))
        finally:
            c.close()

        # 6. AHK_MCP_TOOL_PROFILE env overrides default
        c_env = AggClient(["--config", empty_cfg], env={"AHK_MCP_TOOL_PROFILE": "compact"})
        try:
            names_env, _ = c_env.tool_names()
            check("AHK_MCP_TOOL_PROFILE=compact shrinks tools/list",
                  len(names_env) == 9,
                  f"count={len(names_env)} names={names_env}")
        finally:
            c_env.close()

        # 7. Hybrid semantic rerank against local OpenAI-compatible /v1/embeddings mock
        emb_state = MockEmbedState()

        class _EmbedHttp(http.server.ThreadingHTTPServer):
            daemon_threads = True
            request_queue_size = 32

        srv = _EmbedHttp(("127.0.0.1", 0), make_embed_handler(emb_state))
        emb_port = srv.server_address[1]
        t = threading.Thread(target=srv.serve_forever, daemon=True)
        t.start()
        try:
            hyb_cfg = os.path.join(tmp, "hybrid.json")
            with open(hyb_cfg, "w", encoding="utf-8") as f:
                json.dump({
                    "toolProfile": "compact",
                    "rag": {
                        "mode": "hybrid",
                        "embedUrl": f"http://127.0.0.1:{emb_port}/v1/embeddings",
                        "embedModel": "mock-embed",
                        "topK": 6,
                    },
                }, f, indent=2)
            c_hyb = AggClient(["--config", hyb_cfg])
            try:
                r1 = c_hyb.tool("tool_search", {"query": "hardware memory write dr0"})
                r2 = c_hyb.tool("tool_search", {"query": "ghydra rva crash decompile"})
                m1 = [m["name"] for m in r1.get("matches", [])]
                m2 = [m["name"] for m in r2.get("matches", [])]
                # Catalog embeddings should be cached after first search (2 calls on r1: catalog+query, 1 call on r2: query)
                check("semantic rerank returns mode='hybrid' and caches catalog embeddings",
                      r1.get("ok") is True and r1.get("mode") == "hybrid"
                      and r2.get("ok") is True and r2.get("mode") == "hybrid"
                      and "watchpoint_set" in m1[:3]
                      and ("ghydra_decompile" in m2[:3] or "ghydra_sync_crash" in m2[:3])
                      and emb_state.calls == 3,
                      repr((r1, r2, emb_state.calls)))
            finally:
                c_hyb.close()
        finally:
            srv.shutdown()
            srv.server_close()
    finally:
        shutil.rmtree(tmp, ignore_errors=True)

    print(f"Tool RAG summary: {failures} failure(s)")
    return 1 if failures else 0


if __name__ == "__main__":
    sys.exit(main())
