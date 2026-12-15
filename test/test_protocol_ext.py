"""Gate 23: MCP protocol extensions (P2).

Covers version negotiation, capabilities, tool annotations/title/outputSchema/
structuredContent, prompts, completion, resources (list/templates/read/
subscribe), and elicitation gating of destructive operations.
"""
import json
import os
import queue
import subprocess
import sys
import tempfile
import threading
import time

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
from test_uia import HUB


def _empty_cfg():
    fd, path = tempfile.mkstemp(prefix="ahk-p2-cfg-", suffix=".json")
    os.write(fd, b"{}")
    os.close(fd)
    return path


class Client:
    def __init__(self, caps=None, protocol="2025-06-18"):
        env = os.environ.copy()
        env["AHK_MCP_CONFIG"] = _empty_cfg()
        self.proc = subprocess.Popen([HUB], stdin=subprocess.PIPE, stdout=subprocess.PIPE,
                                     stderr=subprocess.PIPE, env=env)
        self.q = queue.Queue()
        self.next_id = 1
        self.notifications = []
        self.elicit_requests = []
        self.elicit_action = "accept"
        self.elicit_content = {"confirm": True}
        threading.Thread(target=self._read, daemon=True).start()
        self.init_result = self.call("initialize", {
            "protocolVersion": protocol, "capabilities": caps or {},
            "clientInfo": {"name": "p2-gate", "version": "1"}})["result"]

    def _read(self):
        for raw in self.proc.stdout:
            self.q.put(raw.decode("utf-8", "replace").rstrip("\r\n"))

    def _send(self, obj):
        self.proc.stdin.write((json.dumps(obj) + "\n").encode("utf-8"))
        self.proc.stdin.flush()

    def _process(self, msg):
        if "method" in msg and "id" in msg:
            m = msg["method"]
            if m == "elicitation/create":
                self.elicit_requests.append(msg)
                self._send({"jsonrpc": "2.0", "id": msg["id"],
                            "result": {"action": self.elicit_action, "content": self.elicit_content}})
            elif m == "ping":
                self._send({"jsonrpc": "2.0", "id": msg["id"], "result": {}})
            else:
                self._send({"jsonrpc": "2.0", "id": msg["id"],
                            "error": {"code": -32601, "message": "unsupported server request"}})
            return None
        if "method" in msg and "id" not in msg:
            self.notifications.append(msg)
            return None
        return msg

    def call(self, method, params=None, timeout=60):
        rid = self.next_id
        self.next_id += 1
        req = {"jsonrpc": "2.0", "id": rid, "method": method}
        if params is not None:
            req["params"] = params
        self._send(req)
        deadline = time.time() + timeout
        while time.time() < deadline:
            try:
                line = self.q.get(timeout=max(0.05, deadline - time.time()))
            except queue.Empty:
                break
            msg = json.loads(line)
            processed = self._process(msg)
            if processed is not None and processed.get("id") == rid:
                return processed
        raise TimeoutError(method)

    def tool(self, name, args=None, timeout=60):
        r = self.call("tools/call", {"name": name, "arguments": args or {}}, timeout)
        if "error" in r:
            return {"rpc_error": r["error"]}
        return r["result"]

    def tool_json(self, name, args=None, timeout=60):
        r = self.tool(name, args, timeout)
        return json.loads(r["content"][0]["text"])

    def close(self):
        try:
            self.proc.stdin.close()
        except OSError:
            pass
        try:
            self.proc.wait(timeout=10)
        except subprocess.TimeoutExpired:
            self.proc.kill()


def main():
    failures = []

    def check(cond, label):
        print(("PASS" if cond else "FAIL") + ": " + label)
        if not cond:
            failures.append(label)

    c = Client(caps={"elicitation": {}, "tasks": {}}, protocol="2025-06-18")
    try:
        check(c.init_result.get("protocolVersion") == "2025-06-18", "negotiates requested 2025-06-18")
        caps = c.init_result.get("capabilities", {})
        for k in ("tools", "resources", "prompts", "completions", "tasks"):
            check(k in caps, f"capability declared: {k}")
        check(caps.get("resources", {}).get("subscribe") is True, "resources.subscribe capability")
        check(caps.get("tasks", {}).get("requests", {}).get("tools", {}).get("call") is not None,
              "tasks.requests.tools.call capability")

        tl = c.call("tools/list")["result"]["tools"]
        check(len(tl) == 64, f"tool count still 64 (got {len(tl)})")
        by = {t["name"]: t for t in tl}
        check(all("annotations" in t and "title" in t and "execution" in t for t in tl),
              "every tool has annotations/title/execution")
        check(by["uia_windows"]["annotations"]["readOnlyHint"] is True, "uia_windows readOnlyHint")
        check(by["var_set"]["annotations"]["destructiveHint"] is True, "var_set destructiveHint")
        check(by["run"]["execution"]["taskSupport"] == "optional", "run taskSupport optional")
        check(by["version"]["execution"]["taskSupport"] == "forbidden", "version taskSupport forbidden")
        check("outputSchema" in by["uia_windows"], "uia_windows has outputSchema")

        uw = c.tool("uia_windows", {})
        check("structuredContent" in uw, "uia_windows returns structuredContent")
        check(uw.get("structuredContent", {}).get("ok") is True, "structuredContent.ok true")
        ver = c.tool("version", {})
        check("structuredContent" not in ver, "version (no schema) has no structuredContent")

        pl = c.call("prompts/list")["result"]["prompts"]
        check(len(pl) >= 4, "prompts/list non-empty")
        pg = c.call("prompts/get", {"name": "debug-script", "arguments": {"file": "x.ahk"}})["result"]
        check("x.ahk" in pg["messages"][0]["content"]["text"], "prompts/get interpolates args")
        badp = c.call("prompts/get", {"name": "nope"})
        check("error" in badp, "negative: unknown prompt errors")

        comp = c.call("completion/complete",
                      {"ref": {"type": "ref/tool"}, "argument": {"name": "name", "value": "uia"}})["result"]
        vals = comp["completion"]["values"]
        check("uia_windows" in vals and "uia_tree" in vals, "completion completes tool names")
        compi = c.call("completion/complete",
                       {"ref": {"type": "ref/tool"}, "argument": {"name": "interpreter", "value": ""}})["result"]
        check("v2" in compi["completion"]["values"], "completion completes interpreter names")

        rl = c.call("resources/list")["result"]["resources"]
        uris = {r["uri"] for r in rl}
        check("ahk://system/info" in uris and "ahk://templates/hotkey-toggle" in uris,
              "resources/list includes system + templates")
        rt = c.call("resources/templates/list")["result"]["resourceTemplates"]
        check(any("sessionId" in t["uriTemplate"] for t in rt), "resources/templates/list session template")
        rr = c.call("resources/read", {"uri": "ahk://system/info"})["result"]
        check(json.loads(rr["contents"][0]["text"]).get("ok") is not None or
              "oracles" in rr["contents"][0]["text"], "resources/read system/info")
        tpl = c.call("resources/read", {"uri": "ahk://templates/hotkey-toggle"})["result"]
        check("#Requires" in tpl["contents"][0]["text"], "resources/read template content")
        badr = c.call("resources/read", {"uri": "ahk://nope"})
        check("error" in badr, "negative: unknown resource errors")
        sub = c.call("resources/subscribe", {"uri": "ahk://sessions"})
        check("result" in sub, "resources/subscribe ok")
        unsub = c.call("resources/unsubscribe", {"uri": "ahk://sessions"})
        check("result" in unsub, "resources/unsubscribe ok")

        # Elicitation: decline blocks the destructive op.
        c.elicit_action = "decline"
        c.elicit_content = {}
        dec = c.tool("var_set", {"session_id": "bogus", "name": "x", "value": "1"})
        check(dec.get("isError") is True, "elicitation decline -> isError")
        check("declined via elicitation" in dec["content"][0]["text"], "decline message present")
        check(len(c.elicit_requests) == 1, "one elicitation/create sent")
        check(c.elicit_requests[0]["method"] == "elicitation/create", "elicitation method correct")
        check("requestedSchema" in c.elicit_requests[0]["params"], "elicitation carries requestedSchema")

        # Elicitation: accept proceeds to the tool (normal tool error, not declined).
        c.elicit_action = "accept"
        c.elicit_content = {"confirm": True}
        acc = c.tool("var_set", {"session_id": "bogus", "name": "x", "value": "1"})
        check("declined via elicitation" not in acc["content"][0]["text"],
              "elicitation accept proceeds to tool")
        check(len(c.elicit_requests) == 2, "second elicitation/create sent")
    finally:
        c.close()

    # No elicitation capability -> byte-identical path, no elicitation request.
    c2 = Client(caps={}, protocol="2025-03-26")
    try:
        check(c2.init_result.get("protocolVersion") == "2025-03-26", "negotiates 2025-03-26")
        r = c2.tool("var_set", {"session_id": "bogus", "name": "x", "value": "1"})
        check(len(c2.elicit_requests) == 0, "no elicitation without capability")
        check("declined via elicitation" not in r["content"][0]["text"],
              "no-capability path unchanged")
    finally:
        c2.close()

    # Unknown protocol version falls back to latest supported.
    c3 = Client(caps={}, protocol="1999-01-01")
    try:
        check(c3.init_result.get("protocolVersion") == "2025-11-25",
              "unknown version negotiates to 2025-11-25")
    finally:
        c3.close()

    print(f"\n{len(failures)} failure(s)")
    return 1 if failures else 0


if __name__ == "__main__":
    raise SystemExit(main())
