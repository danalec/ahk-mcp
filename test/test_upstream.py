"""Gate 9 tests: ahk-mcp as an MCP aggregator for third-party upstream servers
(stdio, TCP, Streamable HTTP with JSON + SSE), verbatim tools/call passthrough,
tools/list_changed, timeouts, crash auto-restart, persistence, and recursion guard."""
import json
import os
import queue
import shutil
import subprocess
import sys
import tempfile
import time

HERE = os.path.dirname(os.path.abspath(__file__))
ROOT = os.path.dirname(HERE)
HUB = os.path.join(ROOT, "bin", "ahk-mcp.exe")
MOCK = os.path.join(HERE, "mock_mcp_server.py")
sys.path.insert(0, HERE)
from test_protocol import HubClient  # noqa: E402

BUILTIN_TOOLS = 62


class AggClient(HubClient):
    """HubClient that tolerates async server notifications interleaved with replies."""

    def __init__(self, *a, **kw):
        super().__init__(*a, **kw)
        self.notifications = []

    def call(self, method, params=None, req_id=None, timeout=60):
        rid = self.next_id if req_id is None else req_id
        if req_id is None:
            self.next_id += 1
        req = {"jsonrpc": "2.0", "id": rid, "method": method}
        if params is not None:
            req["params"] = params
        self.send_raw(json.dumps(req))
        deadline = time.time() + timeout
        while True:
            line = self.recv(timeout=max(0.1, deadline - time.time()))
            msg = json.loads(line)
            if "id" not in msg and "method" in msg:
                self.notifications.append(msg)
                continue
            if msg.get("id") == rid:
                return msg

    def raw_call(self, name, arguments=None, timeout=60):
        resp = self.call("tools/call", {"name": name, "arguments": arguments or {}}, timeout=timeout)
        return resp.get("result", resp)

    def wait_notification(self, method, timeout=10):
        deadline = time.time() + timeout
        while time.time() < deadline:
            for n in self.notifications:
                if n.get("method") == method:
                    self.notifications.remove(n)
                    return True
            try:
                line = self.recv(timeout=0.25)
            except queue.Empty:
                continue
            msg = json.loads(line)
            if "id" not in msg and "method" in msg:
                self.notifications.append(msg)
        return False

    def tool_names(self):
        tl = self.call("tools/list")
        return [t["name"] for t in tl.get("result", {}).get("tools", [])], tl


def text_of(result):
    return "\n".join(c.get("text", "") for c in result.get("content", []) if c.get("type") == "text")


def start_mock(mode):
    p = subprocess.Popen([sys.executable, "-I", "-u", MOCK, "--mode", mode],
                         stdout=subprocess.PIPE, stderr=subprocess.DEVNULL, text=True)
    line = p.stdout.readline().strip()
    assert line.startswith("PORT="), line
    return p, int(line.split("=", 1)[1])


def main():
    failures = 0

    def check(name, cond, detail=""):
        nonlocal failures
        if cond:
            print(f"PASS  {name}")
        else:
            failures += 1
            print(f"FAIL  {name}: {detail}")

    tmp = tempfile.mkdtemp(prefix="ahk-upstream-")
    empty_cfg = os.path.join(tmp, "none.json")
    stdio_spec = {"command": sys.executable, "args": ["-I", "-u", MOCK, "--mode", "stdio"], "timeoutMs": 20000}
    http_proc = None
    tcp_proc = None
    try:
        http_proc, http_port = start_mock("http")
        tcp_proc, tcp_port = start_mock("tcp")
        c = AggClient(["--config", empty_cfg, "--upstream", "mock=" + json.dumps(stdio_spec)])
        try:
            init = c.call("initialize", {"protocolVersion": "2025-03-26"})
            c.send_raw(json.dumps({"jsonrpc": "2.0", "method": "notifications/initialized"}))
            check("initialize advertises tools.listChanged",
                  init.get("result", {}).get("capabilities", {}).get("tools", {}).get("listChanged") is True,
                  repr(init))

            names, _ = c.tool_names()
            ups = sorted(n for n in names if n.startswith("mock__"))
            check("stdio upstream tools aggregated with prefix (dotted name sanitized)",
                  len(names) == BUILTIN_TOOLS + 7
                  and ups == sorted(["mock__echo", "mock__add", "mock__fail", "mock__slow", "mock__crash",
                                     "mock__dotted_name", "mock__grow"])
                  and {"upstream_config", "upstream_call"}.issubset(names),
                  f"count={len(names)} ups={ups}")

            r = c.raw_call("mock__echo", {"text": "hi"})
            check("tools/call forwarded verbatim (stray stdout + interleaved notification ignored)",
                  text_of(r) == "echo:hi" and not r.get("isError"), repr(r))
            r = c.raw_call("mock__add", {"a": 2, "b": 40})
            check("structuredContent passthrough", r.get("structuredContent") == {"sum": 42}, repr(r))
            r = c.raw_call("mock__fail")
            check("upstream isError passthrough", r.get("isError") is True and text_of(r) == "boom", repr(r))
            r = c.raw_call("mock__dotted_name")
            check("sanitized tool name maps back to original 'dotted.name'", text_of(r) == "dotted-ok", repr(r))

            uc = c.tool("upstream_call", {"upstream": "mock", "tool": "add", "arguments": {"a": 1, "b": 2}})
            check("upstream_call by original name returns parsed json + structuredContent",
                  uc.get("ok") is True and uc.get("json") == {"sum": 3} and uc.get("structuredContent") == {"sum": 3},
                  repr(uc))

            t0 = time.time()
            to = c.tool("upstream_call", {"upstream": "mock", "tool": "slow", "arguments": {"ms": 3000}, "timeout_ms": 500})
            dt = time.time() - t0
            r = c.raw_call("mock__echo", {"text": "after-timeout"})
            check("per-call timeout enforced; late reply discarded and upstream stays usable",
                  to.get("ok") is False and "timed out" in to.get("error", "") and dt < 2.5
                  and text_of(r) == "echo:after-timeout",
                  repr((to, dt, r)))

            c.raw_call("mock__grow")
            got_lc = c.wait_notification("notifications/tools/list_changed", timeout=10)
            names2, _ = c.tool_names()
            r = c.raw_call("mock__extra")
            check("upstream tools/list_changed propagates to host and adds new tool",
                  got_lc and "mock__extra" in names2 and text_of(r) == "extra-ok",
                  repr((got_lc, [n for n in names2 if n.startswith("mock__")])))

            r = c.raw_call("mock__crash")
            st = c.tool("upstream_config", {"action": "list"})
            mock_st = next((u for u in st.get("upstreams", []) if u["name"] == "mock"), {})
            check("upstream crash surfaces isError, lastError, and stderr tail",
                  r.get("isError") is True and "exited with code 3" in mock_st.get("lastError", "")
                  and "mock crashing" in mock_st.get("stderrTail", ""),
                  repr((r, mock_st)))
            r = c.raw_call("mock__echo", {"text": "revived"})
            st = c.tool("upstream_config", {})
            mock_st = next((u for u in st.get("upstreams", []) if u["name"] == "mock"), {})
            check("crashed stdio upstream auto-restarts on next call",
                  text_of(r) == "echo:revived" and mock_st.get("connected") is True and mock_st.get("restarts", 0) >= 1,
                  repr((r, mock_st)))

            # Streamable HTTP (JSON + SSE responses, session id, custom header)
            bad = c.tool("upstream_config", {"action": "add", "name": "web_noauth",
                                             "url": f"http://127.0.0.1:{http_port}/mcp"})
            noauth = next((u for u in bad.get("upstreams", []) if u["name"] == "web_noauth"), {})
            check("HTTP upstream without auth header reports 401 without crashing hub",
                  bad.get("ok") is True and "401" in bad.get("error", "") and noauth.get("connected") is False,
                  repr(bad))
            c.tool("upstream_config", {"action": "remove", "name": "web_noauth"})

            add = c.tool("upstream_config", {"action": "add", "name": "web",
                                             "url": f"http://127.0.0.1:{http_port}/mcp",
                                             "headers": {"X-Test-Auth": "secret"}, "exclude": ["crash"]})
            web = next((u for u in add.get("upstreams", []) if u["name"] == "web"), {})
            web_tools = [t["name"] for t in web.get("tools", [])]
            got_lc = c.wait_notification("notifications/tools/list_changed", timeout=10)
            check("upstream_config add Streamable HTTP upstream (exclude filter, list_changed)",
                  add.get("ok") is True and web.get("connected") is True and web.get("transport") == "http"
                  and "web__echo" in web_tools and "web__crash" not in web_tools and got_lc,
                  repr((add, got_lc)))
            r1 = c.raw_call("web__echo", {"text": "sse"})
            r2 = c.raw_call("web__add", {"a": 5, "b": 6})
            r3 = c.raw_call("web__fail")
            check("HTTP upstream: SSE + JSON replies with Mcp-Session-Id",
                  text_of(r1) == "echo:sse" and r2.get("structuredContent") == {"sum": 11} and r3.get("isError") is True,
                  repr((r1, r2, r3)))

            # TCP (newline JSON-RPC)
            add = c.tool("upstream_config", {"action": "add", "name": "sock", "tcp": f"127.0.0.1:{tcp_port}",
                                             "include": ["echo", "add"]})
            sock = next((u for u in add.get("upstreams", []) if u["name"] == "sock"), {})
            r = c.raw_call("sock__echo", {"text": "tcp"})
            check("TCP upstream with include filter",
                  sock.get("connected") is True and sorted(t["name"] for t in sock.get("tools", [])) == ["sock__add", "sock__echo"]
                  and text_of(r) == "echo:tcp",
                  repr((add, r)))

            bad_name = c.tool("upstream_config", {"action": "add", "name": "bad name", "command": "x"})
            bad_sse = c.tool("upstream_config", {"action": "add", "name": "legacy", "type": "sse", "url": "http://x/sse"})
            check("invalid upstream name and legacy SSE transport rejected",
                  bad_name.get("ok") is False and bad_sse.get("ok") is False and "SSE" in bad_sse.get("error", ""),
                  repr((bad_name, bad_sse)))

            # Persistence merges with oracle config
            cfg = os.path.join(tmp, "agg.json")
            c.tool("oracle_config", {"hashes": {"v2": "a" * 64}, "save": True, "config_path": cfg})
            sv = c.tool("upstream_config", {"action": "save", "config_path": cfg})
            c.tool("oracle_config", {"action": "save", "config_path": cfg})
            with open(cfg, "r", encoding="utf-8") as f:
                saved = json.load(f)
            check("upstream save merges into config JSON alongside oracles",
                  sv.get("saved") is True and set(saved.get("upstreams", {}).keys()) == {"mock", "web", "sock"}
                  and saved.get("oracles", {}).get("v2", {}).get("sha256") == "a" * 64,
                  repr(saved))

            rm = c.tool("upstream_config", {"action": "remove", "name": "web"})
            names3, _ = c.tool_names()
            check("remove upstream drops its tools",
                  rm.get("ok") is True and not any(n.startswith("web__") for n in names3), repr(names3[-12:]))
        finally:
            c.close()

        # Fresh hub loads saved upstreams from --config
        c2 = AggClient(["--config", cfg])
        try:
            names, _ = c2.tool_names()
            r = c2.raw_call("sock__add", {"a": 20, "b": 22})
            st2 = c2.tool("upstream_config", {})
            check("fresh hub auto-starts upstreams persisted in config",
                  "mock__echo" in names and "web__echo" in names and r.get("structuredContent") == {"sum": 42},
                  repr(([n for n in names if "__" in n], st2)))
        finally:
            c2.close()

        # `mcpServers` alias (paste an existing host config block)
        alias_cfg = os.path.join(tmp, "alias.json")
        with open(alias_cfg, "w", encoding="utf-8") as f:
            json.dump({"mcpServers": {"m2": stdio_spec}}, f)
        c3 = AggClient(["--config", alias_cfg])
        try:
            r = c3.raw_call("m2__echo", {"text": "alias"})
            check("mcpServers alias accepted in config", text_of(r) == "echo:alias", repr(r))
        finally:
            c3.close()

        # Hub as its own upstream (depth 1), and recursion guard at depth 2
        c4 = AggClient(["--config", empty_cfg, "--upstream", "self=" + json.dumps({"command": HUB, "args": ["--config", empty_cfg]})])
        try:
            r = c4.raw_call("self__version", {"interpreter": "v2.1"}, timeout=60)
            inner = json.loads(text_of(r) or "{}")
            check("ahk-mcp can aggregate another ahk-mcp (depth 1)",
                  inner.get("ok") is True and inner.get("interpreter") == "v2.1", repr(r))
        finally:
            c4.close()
        c5 = AggClient(["--config", empty_cfg, "--upstream", "mock=" + json.dumps(stdio_spec)],
                       env={"AHK_MCP_HUB_DEPTH": "2"})
        try:
            names, _ = c5.tool_names()
            st = c5.tool("upstream_config", {})
            check("recursion guard disables upstreams at AHK_MCP_HUB_DEPTH=2",
                  not any(n.startswith("mock__") for n in names)
                  and any("recursion" in w for w in st.get("warnings", [])),
                  repr(st))
        finally:
            c5.close()
    finally:
        for p in (http_proc, tcp_proc):
            if p is not None:
                p.kill()
                p.wait(timeout=5)
        shutil.rmtree(tmp, ignore_errors=True)

    print(f"Upstream summary: {failures} failure(s)")
    return 1 if failures else 0


if __name__ == "__main__":
    sys.exit(main())
