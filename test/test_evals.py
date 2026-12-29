"""Gate 30: assertion-based MCP evals (evals/mcp-evals.json).

A functional eval harness (parity with TrueCrime's eval grader): spawns the hub,
runs each eval's tool, and checks contains / not_contains / path_equals
assertions against the tool result.
"""
import json
import os
import queue
import subprocess
import sys
import tempfile
import threading

HERE = os.path.dirname(os.path.abspath(__file__))
ROOT = os.path.dirname(HERE)
HUB = os.path.join(ROOT, "bin", "ahk-mcp.exe")
CORPUS = os.path.join(ROOT, "evals", "mcp-evals.json")


class Hub:
    def __init__(self):
        fd, cfg = tempfile.mkstemp(suffix=".json")
        os.write(fd, b"{}")
        os.close(fd)
        env = os.environ.copy()
        env["AHK_MCP_CONFIG"] = cfg
        self.proc = subprocess.Popen([HUB], stdin=subprocess.PIPE, stdout=subprocess.PIPE,
                                     stderr=subprocess.PIPE, env=env)
        self.q = queue.Queue()
        self.nid = 1
        threading.Thread(target=self._read, daemon=True).start()

    def _read(self):
        for raw in self.proc.stdout:
            self.q.put(raw.decode("utf-8", "replace").rstrip("\r\n"))

    def call(self, method, params=None, timeout=60):
        rid = self.nid
        self.nid += 1
        req = {"jsonrpc": "2.0", "id": rid, "method": method}
        if params is not None:
            req["params"] = params
        self.proc.stdin.write((json.dumps(req) + "\n").encode())
        self.proc.stdin.flush()
        return json.loads(self.q.get(timeout=timeout))

    def tool(self, name, args):
        r = self.call("tools/call", {"name": name, "arguments": args})
        if "error" in r:
            return None, json.dumps(r["error"])
        return r["result"]["content"][0]["text"], None

    def close(self):
        try:
            self.proc.stdin.close()
            self.proc.wait(timeout=10)
        except Exception:
            self.proc.kill()


def get_path(obj, path):
    cur = obj
    for part in path.split("."):
        if isinstance(cur, dict) and part in cur:
            cur = cur[part]
        else:
            return None
    return cur


def main():
    with open(CORPUS, encoding="utf-8") as f:
        corpus = json.load(f)
    hub = Hub()
    failures = []
    try:
        hub.call("initialize", {"protocolVersion": "2025-06-18", "capabilities": {},
                                "clientInfo": {"name": "evals", "version": "1"}})
        for t in corpus["tests"]:
            text, rpc_err = hub.tool(t["tool"], t.get("input", {}))
            ok = True
            detail = []
            if rpc_err is not None:
                ok = False
                detail.append("rpc_error: " + rpc_err)
            else:
                try:
                    parsed = json.loads(text)
                except Exception:
                    parsed = None
                for a in t.get("assertions", []):
                    kind = a["type"]
                    if kind == "contains":
                        if a["value"] not in text:
                            ok = False; detail.append("missing contains: " + a["value"])
                    elif kind == "not_contains":
                        if a["value"] in text:
                            ok = False; detail.append("unexpected: " + a["value"])
                    elif kind == "path_equals":
                        got = get_path(parsed, a["path"]) if parsed is not None else None
                        if got != a["value"]:
                            ok = False; detail.append(f"path {a['path']}={got!r} != {a['value']!r}")
            print(("PASS" if ok else "FAIL") + ": " + t["id"] + ("" if ok else "  " + "; ".join(detail)))
            if not ok:
                failures.append(t["id"])
    finally:
        hub.close()
    print(f"\n{len(failures)} eval failure(s) of {len(corpus['tests'])}")
    return 1 if failures else 0


if __name__ == "__main__":
    raise SystemExit(main())
