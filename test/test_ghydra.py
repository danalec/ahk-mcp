"""Gate 6 optional GhydraMCP REST integration tests (mock HATEOAS server + offline degradation)."""
import http.server
import json
import os
import subprocess
import sys
import threading
import time
import urllib.parse
import urllib.request

HERE = os.path.dirname(os.path.abspath(__file__))
ROOT = os.path.dirname(HERE)
HUB = os.path.join(ROOT, "bin", "ahk-mcp.exe")
sys.path.insert(0, HERE)
from test_protocol import HubClient  # noqa: E402


class MockGhydraState:
    def __init__(self):
        self.comments = []
        self.requests = []


def make_handler(state: MockGhydraState):
    class Handler(http.server.BaseHTTPRequestHandler):
        protocol_version = "HTTP/1.1"

        def log_message(self, fmt, *args):
            pass

        def _send_json(self, code, obj):
            raw = json.dumps(obj).encode("utf-8")
            self.close_connection = True
            self.send_response(code)
            self.send_header("Content-Type", "application/json")
            self.send_header("Content-Length", str(len(raw)))
            self.send_header("Connection", "close")
            self.end_headers()
            self.wfile.write(raw)
            self.wfile.flush()

        def do_GET(self):
            parsed = urllib.parse.urlparse(self.path)
            path = parsed.path
            qs = urllib.parse.parse_qs(parsed.query)
            state.requests.append(("GET", path, parsed.query))

            if path == "/plugin-version":
                self._send_json(200, {"pluginVersion": "2.4.0-mock", "ghidraVersion": "11.3"})
                return
            if path == "/program":
                self._send_json(200, {"name": "AutoHotkey64.exe", "imageBase": "0x140000000"})
                return
            if path == "/functions":
                self._send_json(200, {
                    "functions": [
                        {"name": "Debugger::PreExecLine", "address": "0x140008a48"},
                        {"name": "Debugger::Connect", "address": "0x140014200"},
                        {"name": "Debugger::status", "address": "0x1400090ec"},
                        {"name": "BIF_NumPut", "address": "0x140042100"},
                    ]
                })
                return
            if path == "/data":
                self._send_json(200, {
                    "data": [
                        {"name": "g_script", "address": "0x14013a5b0"},
                        {"name": "Line::sSourceFile", "address": "0x140138ec0"},
                    ]
                })
                return
            if path.startswith("/functions/by-name/"):
                name = urllib.parse.unquote(path[len("/functions/by-name/"):])
                if path.endswith("/decompile"):
                    self._send_json(200, {"name": name, "decompiled": f"void {name}(void) {{ /* mocked */ }}"})
                else:
                    self._send_json(200, {
                        "name": name,
                        "address": "0x140008a48",
                        "_links": {"decompile": {"href": "/functions/0x140008a48/decompile"}},
                    })
                return
            if path.startswith("/functions/") and path.endswith("/decompile"):
                addr = path[len("/functions/"):-len("/decompile")]
                self._send_json(200, {
                    "address": addr,
                    "name": "BIF_NumPut" if "42100" in addr else "PreExecLine",
                    "decompiled": f"// Decompiled @ {addr}\nint fn_{addr}(void) {{ return 1; }}",
                })
                return
            if path == "/xrefs":
                self._send_json(200, {
                    "address": qs.get("to", qs.get("from", [""]))[0],
                    "xrefs": [{"from": "0x140001122", "type": "UNCONDITIONAL_CALL"}],
                })
                return
            if path == "/strings":
                self._send_json(200, {
                    "query": qs.get("query", [""])[0],
                    "matches": [{"address": "0x1400e1000", "value": "breakpoint_set"}],
                })
                return
            self._send_json(404, {"error": "not found"})

        def do_POST(self):
            length = int(self.headers.get("Content-Length", "0") or "0")
            body = self.rfile.read(length).decode("utf-8", "replace")
            state.requests.append(("POST", self.path, body))
            if self.path == "/comments":
                doc = json.loads(body) if body else {}
                state.comments.append(doc)
                self._send_json(200, {"ok": True, "address": doc.get("address")})
                return
            self._send_json(404, {"error": "not found"})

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

    # 1. Offline graceful degradation (unreachable explicit port -> fast offline status + AHK tools unaffected)
    c_off = HubClient(["--ghydra-url", "http://127.0.0.1:19999"])
    try:
        st_off = c_off.tool("ghydra_status", {})
        r_ok = c_off.tool("run", {"source": '#NoTrayIcon\nFileAppend("still-works", "*")\n', "interpreter": "v2.1"})
        check("offline GhydraMCP degrades gracefully",
              st_off.get("ok") is True and st_off.get("connected") is False
              and r_ok.get("ok") is True and r_ok.get("output") == "still-works",
              repr((st_off, r_ok)))
    finally:
        c_off.close()

    # 2. Mock HATEOAS GhydraMCP server integration
    state = MockGhydraState()

    class _GhydraHttp(http.server.ThreadingHTTPServer):
        daemon_threads = True
        allow_reuse_address = True
        request_queue_size = 32

    srv = _GhydraHttp(("127.0.0.1", 0), make_handler(state))
    port = srv.server_address[1]
    t = threading.Thread(target=srv.serve_forever, daemon=True)
    t.start()

    # Wait for serve_forever() to accept HTTP requests before spawning ahk-mcp.exe
    for _ in range(25):
        try:
            with urllib.request.urlopen(f"http://127.0.0.1:{port}/plugin-version", timeout=1) as resp:
                if resp.status == 200:
                    break
        except Exception:
            time.sleep(0.05)
    state.requests.clear()

    c = HubClient(["--ghydra-url", f"http://127.0.0.1:{port}"])
    try:
        st = c.tool("ghydra_status", {})
        check("ghydra_status connects and reads program imageBase",
              st.get("ok") is True and st.get("connected") is True
              and st.get("pluginVersion") == "2.4.0-mock"
              and st.get("programName") == "AutoHotkey64.exe"
              and st.get("ghidraImageBase") == "0x140000000",
              repr(st))

        # VA -> RVA -> Ghidra VA rebasing + HATEOAS name resolution
        dec_va = c.tool("ghydra_decompile", {"target": "0x7FF710042100", "runtime_base": "0x7FF710000000"})
        dec_nm = c.tool("ghydra_decompile", {"target": "Debugger::PreExecLine"})
        check("ghydra_decompile rebases runtime VA and resolves HATEOAS symbol",
              dec_va.get("ok") is True and dec_va.get("ghidraAddress") == "0x140042100"
              and "0x140042100" in dec_va.get("result", {}).get("decompiled", "")
              and dec_nm.get("ok") is True
              and "0x140008a48" in dec_nm.get("result", {}).get("decompiled", ""),
              repr((dec_va, dec_nm)))

        xr_a = c.tool("ghydra_xrefs", {"target": "0x7FF710008a48", "runtime_base": "0x7FF710000000"})
        xr_s = c.tool("ghydra_xrefs", {"target": "breakpoint_set"})
        check("ghydra_xrefs queries address xrefs and strings",
              xr_a.get("ok") is True and len(xr_a.get("result", {}).get("xrefs", [])) == 1
              and xr_s.get("ok") is True and len(xr_s.get("result", {}).get("matches", [])) == 1,
              repr((xr_a, xr_s)))

        # End-to-end crash sync from a real v2.1 AV crash report
        av = c.tool("run", {"source": '#NoTrayIcon\nNumPut("Int64", 1, 0x7FFFFFFF0000)\n', "interpreter": "v2.1", "trace": True})
        cr = av.get("crashReport", {})
        sync = c.tool("ghydra_sync_crash", {"crash_report": cr})
        check("ghydra_sync_crash rebases real AV crash into Ghidra comments",
              av.get("died") is True and sync.get("ok") is True
              and len(sync.get("annotations", [])) >= 1
              and len(state.comments) >= 1
              and any(":2" in cm.get("comment", "") and "0xC0000005" in cm.get("comment", "") for cm in state.comments),
              repr((sync, state.comments)))

        prof = c.tool("ghydra_discover_profile", {"oracle": "ahk-v2.1-alpha.39-x64"})
        rvas = prof.get("profile", {}).get("rvas", {})
        check("ghydra_discover_profile synthesizes Tier-1 RVA skeleton",
              prof.get("ok") is True
              and rvas.get("preExecLine") == 0x8A48
              and rvas.get("g_script") == 0x13A5B0
              and rvas.get("dbgpCommands", {}).get("status") == 0x90EC,
              repr(prof))
    finally:
        c.close()
        srv.shutdown()
        srv.server_close()

    print(f"GhydraMCP summary: {failures} failure(s)")
    return 1 if failures else 0


if __name__ == "__main__":
    sys.exit(main())
