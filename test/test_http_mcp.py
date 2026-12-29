"""Gate 31: Streamable HTTP MCP transport (POST /mcp) + stdio non-regression.

Spawns the hub with --http-mcp on an ephemeral loopback port, reads the URL/token
from stderr, exercises JSON-RPC over HTTP (initialize/tools/prompts/resources/
completion/tasks), checks token auth, and confirms the stdio path still works.
"""
import json
import os
import re
import subprocess
import sys
import tempfile
import threading
import time
import urllib.request
import urllib.error

HERE = os.path.dirname(os.path.abspath(__file__))
ROOT = os.path.dirname(HERE)
HUB = os.path.join(ROOT, "bin", "ahk-mcp.exe")


def main():
    failures = []

    def check(cond, label):
        print(("PASS" if cond else "FAIL") + ": " + label)
        if not cond:
            failures.append(label)

    fd, cfg = tempfile.mkstemp(suffix=".json")
    os.write(fd, b"{}")
    os.close(fd)
    env = os.environ.copy()
    env["AHK_MCP_CONFIG"] = cfg
    proc = subprocess.Popen([HUB, "--http-mcp", "127.0.0.1:0"],
                            stdin=subprocess.PIPE, stdout=subprocess.PIPE,
                            stderr=subprocess.PIPE, env=env)
    banner = {}

    def read_err():
        for raw in proc.stderr:
            line = raw.decode("utf-8", "replace")
            m = re.search(r"HTTP MCP: (http://\S+) token=(\w+)", line)
            if m:
                banner["url"] = m.group(1)
                banner["token"] = m.group(2)

    threading.Thread(target=read_err, daemon=True).start()
    for _ in range(100):
        if "url" in banner:
            break
        time.sleep(0.1)

    try:
        check("url" in banner, "HTTP MCP banner emitted (url+token)")
        if "url" not in banner:
            return 1
        url, token = banner["url"], banner["token"]

        def rpc(method, params=None, tok=token, rid=1):
            body = {"jsonrpc": "2.0", "id": rid, "method": method}
            if params is not None:
                body["params"] = params
            req = urllib.request.Request(url, data=json.dumps(body).encode(),
                                         method="POST")
            req.add_header("Content-Type", "application/json")
            if tok:
                req.add_header("x-ahk-token", tok)
            with urllib.request.urlopen(req, timeout=30) as r:
                return r.status, json.loads(r.read().decode())

        st, init = rpc("initialize", {"protocolVersion": "2025-06-18", "capabilities": {},
                                      "clientInfo": {"name": "http-gate", "version": "1"}})
        check(st == 200 and init["result"]["protocolVersion"] == "2025-06-18", "HTTP initialize negotiates")
        check("tasks" in init["result"]["capabilities"], "HTTP capabilities include tasks")

        st, tl = rpc("tools/list", rid=2)
        check(st == 200 and len(tl["result"]["tools"]) == 73, "HTTP tools/list == 73")

        st, ver = rpc("tools/call", {"name": "version", "arguments": {}}, rid=3)
        check(st == 200 and "oracles" in ver["result"]["content"][0]["text"], "HTTP tools/call version")

        st, chk = rpc("tools/call", {"name": "check",
                                     "arguments": {"source": "#Requires AutoHotkey v2.0\nMsgBox(\"hi\")\n"}}, rid=4)
        cj = json.loads(chk["result"]["content"][0]["text"])
        check(cj.get("ok") is True, "HTTP check valid script ok")

        st, pl = rpc("prompts/list", rid=5)
        check(st == 200 and len(pl["result"]["prompts"]) >= 4, "HTTP prompts/list")
        st, rl = rpc("resources/list", rid=6)
        check(any(r["uri"] == "ahk://system/info" for r in rl["result"]["resources"]), "HTTP resources/list")
        st, cp = rpc("completion/complete",
                     {"ref": {"type": "ref/tool"}, "argument": {"name": "name", "value": "uia"}}, rid=7)
        check("uia_windows" in cp["result"]["completion"]["values"], "HTTP completion")

        # task over HTTP
        st, tk = rpc("tools/call", {"name": "tool_call",
                                    "arguments": {"name": "version", "arguments": {}},
                                    "task": {"ttl": 60000}}, rid=8)
        task = tk["result"].get("task")
        check(task is not None, "HTTP task-augmented call returns CreateTaskResult")
        tid = task["taskId"]
        for _ in range(50):
            st, g = rpc("tasks/get", {"taskId": tid}, rid=9)
            if g["result"]["status"] in ("completed", "failed", "cancelled"):
                break
            time.sleep(0.1)
        check(g["result"]["status"] == "completed", "HTTP task completes")
        st, res = rpc("tasks/result", {"taskId": tid}, rid=10)
        check("content" in res["result"], "HTTP tasks/result returns content")

        # auth: no token -> 401
        try:
            rpc("tools/list", tok=None, rid=11)
            check(False, "negative: missing token rejected")
        except urllib.error.HTTPError as e:
            check(e.code == 401, "negative: missing token -> 401")

        # GET /mcp -> 405 (v1 no SSE push)
        try:
            greq = urllib.request.Request(url, method="GET")
            greq.add_header("x-ahk-token", token)
            urllib.request.urlopen(greq, timeout=10)
            check(False, "negative: GET /mcp rejected")
        except urllib.error.HTTPError as e:
            check(e.code == 405, "negative: GET /mcp -> 405 (v1)")

        # Prometheus /metrics (no token)
        murl = url.rsplit("/", 1)[0] + "/metrics"
        with urllib.request.urlopen(murl, timeout=10) as r:
            mbody = r.read().decode()
            ctype = r.headers.get("Content-Type", "")
        check(r.status == 200 and "text/plain" in ctype, "GET /metrics 200 text/plain")
        check("ahk_mcp_tool_calls_total" in mbody, "/metrics exposes Prometheus counters")

        # stdio non-regression: same process still answers over stdin
        proc.stdin.write((json.dumps({"jsonrpc": "2.0", "id": 99, "method": "initialize",
                                      "params": {"protocolVersion": "2025-03-26", "capabilities": {},
                                                 "clientInfo": {"name": "stdio", "version": "1"}}}) + "\n").encode())
        proc.stdin.flush()
        line = proc.stdout.readline().decode()
        sj = json.loads(line)
        check(sj.get("id") == 99 and sj["result"]["protocolVersion"] == "2025-03-26",
              "stdio path still works (non-regression)")
    finally:
        try:
            proc.stdin.close()
            proc.wait(timeout=10)
        except Exception:
            proc.kill()

    print(f"\n{len(failures)} failure(s)")
    return 1 if failures else 0


if __name__ == "__main__":
    raise SystemExit(main())
