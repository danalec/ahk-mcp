"""Gate 19: Native Debug Adapter Protocol (DAP) stdio & TCP Co-Debug tests."""
import json
import os
import queue
import socket
import subprocess
import sys
import tempfile
import threading
import time

HERE = os.path.dirname(os.path.abspath(__file__))
ROOT = os.path.dirname(HERE)
HUB = os.path.join(ROOT, "bin", "ahk-mcp.exe")
sys.path.insert(0, HERE)
from test_protocol import HubClient  # noqa: E402


class DapClient:
    """Minimal DAP Content-Length framing client over stdio or TCP."""

    def __init__(self, rfile, wfile, close_fn=None):
        self._rfile = rfile
        self._wfile = wfile
        self._close_fn = close_fn
        self._seq = 1
        self._lock = threading.Lock()
        self._replies = {}
        self._reply_cv = threading.Condition()
        self.events = queue.Queue()
        self._closed = False
        self._reader = threading.Thread(target=self._read_loop, daemon=True)
        self._reader.start()

    @classmethod
    def spawn_stdio(cls, extra_args=None):
        cmd = [HUB, "--dap"] + (extra_args or [])
        proc = subprocess.Popen(
            cmd,
            stdin=subprocess.PIPE,
            stdout=subprocess.PIPE,
            stderr=subprocess.PIPE,
        )
        def _close():
            try:
                proc.terminate()
            except Exception:
                pass
            try:
                proc.wait(timeout=3)
            except Exception:
                proc.kill()
        client = cls(proc.stdout, proc.stdin, _close)
        client.proc = proc
        return client

    @classmethod
    def connect_tcp(cls, host, port, timeout=5.0):
        deadline = time.time() + timeout
        last_err = None
        sock = None
        while time.time() < deadline:
            try:
                sock = socket.create_connection((host, port), timeout=5.0)
                break
            except OSError as e:
                last_err = e
                time.sleep(0.05)
        if sock is None:
            raise RuntimeError(f"could not connect to DAP TCP {host}:{port}: {last_err}")
        rfile = sock.makefile("rb")
        wfile = sock.makefile("wb")
        def _close():
            try:
                rfile.close()
                wfile.close()
            except Exception:
                pass
            try:
                sock.close()
            except Exception:
                pass
        return cls(rfile, wfile, _close)

    def _read_exact(self, n):
        buf = bytearray()
        while len(buf) < n:
            chunk = self._rfile.read(n - len(buf))
            if not chunk:
                return None
            buf.extend(chunk)
        return bytes(buf)

    def _read_loop(self):
        try:
            while not self._closed:
                hdrs = bytearray()
                while True:
                    b = self._rfile.read(1)
                    if not b:
                        return
                    hdrs.extend(b)
                    if hdrs.endswith(b"\r\n\r\n") or hdrs.endswith(b"\n\n"):
                        break
                clen = 0
                for line in hdrs.decode("ascii", errors="replace").splitlines():
                    if line.lower().startswith("content-length:"):
                        clen = int(line.split(":", 1)[1].strip())
                if clen <= 0:
                    continue
                body = self._read_exact(clen)
                if body is None:
                    return
                msg = json.loads(body.decode("utf-8"))
                mtype = msg.get("type")
                if mtype == "response":
                    rseq = msg.get("request_seq")
                    with self._reply_cv:
                        self._replies[rseq] = msg
                        self._reply_cv.notify_all()
                elif mtype == "event":
                    self.events.put(msg)
        except Exception:
            pass

    def request(self, command, arguments=None, timeout=12.0):
        with self._lock:
            seq = self._seq
            self._seq += 1
        pkt = {"seq": seq, "type": "request", "command": command}
        if arguments is not None:
            pkt["arguments"] = arguments
        raw = json.dumps(pkt).encode("utf-8")
        frame = f"Content-Length: {len(raw)}\r\n\r\n".encode("ascii") + raw
        self._wfile.write(frame)
        self._wfile.flush()

        deadline = time.time() + timeout
        with self._reply_cv:
            while seq not in self._replies:
                rem = deadline - time.time()
                if rem <= 0:
                    raise TimeoutError(f"DAP request '{command}' timed out")
                self._reply_cv.wait(timeout=rem)
            return self._replies.pop(seq)

    def wait_event(self, event_name, pred=None, timeout=10.0, log_events=None):
        deadline = time.time() + timeout
        while True:
            rem = deadline - time.time()
            if rem <= 0:
                raise TimeoutError(f"Timed out waiting for DAP event '{event_name}'")
            try:
                ev = self.events.get(timeout=min(0.2, rem))
            except queue.Empty:
                continue
            if log_events is not None:
                log_events.append(ev)
            if ev.get("event") == event_name and (pred is None or pred(ev)):
                return ev

    def close(self):
        self._closed = True
        if self._close_fn:
            self._close_fn()


def main():
    failures = 0

    def check(name, cond, detail=""):
        nonlocal failures
        if cond:
            print(f"PASS  {name}")
        else:
            failures += 1
            print(f"FAIL  {name}: {detail}")

    tmp_dir = tempfile.mkdtemp(prefix="ahk-dap-test-")
    script_path = os.path.join(tmp_dir, "demo.ahk")
    with open(script_path, "w", encoding="utf-8") as f:
        f.write(
            "#NoTrayIcon\n"
            "Persistent()\n"
            "total := 0\n"
            "Loop 8 {\n"
            "    i := A_Index\n"
            "    total += i\n"
            "}\n"
            "MsgBox('Suppressed DAP popup', 'DAPTitle')\n"
            "FileAppend('final_total=' total, '*')\n"
            "ExitApp()\n"
        )

    # 1. Full stdio DAP lifecycle: conditional breakpoint + logpoint + stack/vars/setVariable/evaluate + console dialog
    d = DapClient.spawn_stdio()
    evs = []
    try:
        init = d.request("initialize", {"adapterID": "ahk-mcp", "linesStartAt1": True, "columnsStartAt1": True})
        ev_init = d.wait_event("initialized", timeout=5.0, log_events=evs)
        caps = init.get("body", {})
        check("initialize advertises DataBreakpoints, Conditional, LogPoints & emits initialized",
              init.get("success") is True and caps.get("supportsDataBreakpoints") is True
              and caps.get("supportsLogPoints") is True and ev_init.get("event") == "initialized",
              repr(init))

        lres = d.request("launch", {
            "program": script_path,
            "interpreter": "v2.1",
            "stopOnEntry": False,
            "headless": True,
            "suppressDialogs": True,
            "trace": True,
        })
        check("DAP launch succeeds", lres.get("success") is True, repr(lres))

        sbps = d.request("setBreakpoints", {
            "source": {"path": script_path},
            "breakpoints": [
                {"line": 6, "condition": "i == 5"},
                {"line": 7, "logMessage": "loop_log"},
            ],
        })
        bps = sbps.get("body", {}).get("breakpoints", [])
        check("setBreakpoints sets conditional bp & logpoint",
              sbps.get("success") is True and len(bps) == 2 and all(b.get("verified") for b in bps),
              repr(sbps))

        d.request("configurationDone")
        stopped = d.wait_event("stopped", timeout=10.0, log_events=evs)
        check("execution stops on conditional breakpoint",
              stopped.get("body", {}).get("reason") == "breakpoint",
              repr(stopped))

        st = d.request("stackTrace", {"threadId": 1})
        frames = st.get("body", {}).get("stackFrames", [])
        check("stackTrace stops at line 6 with i == 5",
              st.get("success") is True and len(frames) >= 1 and frames[0].get("line") == 6,
              repr(st))

        sc = d.request("scopes", {"frameId": frames[0]["id"]})
        scopes = sc.get("body", {}).get("scopes", [])
        check("scopes exposes Locals, Globals & AHK Runtime",
              len(scopes) >= 3 and scopes[0]["name"] == "Locals",
              repr(scopes))

        g_ref = scopes[1]["variablesReference"]
        g_vars = d.request("variables", {"variablesReference": g_ref}).get("body", {}).get("variables", [])
        g_map = {v["name"]: v["value"] for v in g_vars}
        check("variables reads i == 5 inside conditional stop",
              str(g_map.get("i", "")) == "5",
              repr(g_map))

        ev_expr = d.request("evaluate", {"expression": "total + 100", "frameId": frames[0]["id"]})
        check("evaluate computes expression at breakpoint",
              ev_expr.get("success") is True and str(ev_expr.get("body", {}).get("result", "")) == "110",
              repr(ev_expr))

        sv = d.request("setVariable", {"variablesReference": g_ref, "name": "total", "value": "500"})
        check("setVariable mutates global variable live",
              sv.get("success") is True,
              repr(sv))

        # Remove conditional breakpoint and continue to exit
        d.request("setBreakpoints", {"source": {"path": script_path}, "breakpoints": []})
        d.request("continue", {"threadId": 1})
        d.wait_event("exited", timeout=10.0, log_events=evs)
        d.wait_event("terminated", timeout=5.0, log_events=evs)
        # Drain any remaining queued output events
        while not d.events.empty():
            evs.append(d.events.get_nowait())
        console_outs = [e.get("body", {}).get("output", "") for e in evs if e.get("event") == "output"]
        joined = "\n".join(console_outs)
        check("DAP console receives suppressed MsgBox & stdout output & Logpoints",
              "Suppressed DAP popup" in joined and "final_total=" in joined and "Logpoint" in joined,
              repr(joined))
    finally:
        d.close()

    # 2. Hardware Data Breakpoint (DR0) + Running-mode evaluate & REPL commands
    watch_script = os.path.join(tmp_dir, "watch.ahk")
    with open(watch_script, "w", encoding="utf-8") as f:
        f.write(
            "#NoTrayIcon\n"
            "Persistent()\n"
            "InstallKeybdHook()\n"
            "secret := 10\n"
            "Hotkey('^+k', (*) => 1)\n"
            "Sleep(120)\n"
            "secret := 77\n"
            "Sleep(50)\n"
            "Loop {\n"
            "    Sleep(40)\n"
            "}\n"
        )

    d2 = DapClient.spawn_stdio()
    try:
        d2.request("initialize", {"adapterID": "ahk-mcp"})
        d2.wait_event("initialized")
        d2.request("launch", {
            "program": watch_script,
            "interpreter": "v2.1",
            "stopOnEntry": False,
            "headless": True,
            "suppressDialogs": True,
            "blockHooks": True,
            "trace": True,
        })
        # Stop on line 6 (`Sleep(120)`) after `secret := 10` is allocated
        d2.request("setBreakpoints", {"source": {"path": watch_script}, "breakpoints": [{"line": 6}]})
        d2.request("configurationDone")
        d2.wait_event("stopped", timeout=10.0)
        d2.request("setBreakpoints", {"source": {"path": watch_script}, "breakpoints": []})

        dbi = d2.request("dataBreakpointInfo", {"name": "secret"})
        sdb = d2.request("setDataBreakpoints", {
            "breakpoints": [{"dataId": dbi["body"]["dataId"], "accessType": "write"}]
        })
        check("dataBreakpointInfo & setDataBreakpoints install DR0 hardware watchpoint",
              dbi.get("success") is True and sdb.get("success") is True
              and sdb.get("body", {}).get("breakpoints", [{}])[0].get("verified") is True,
              repr((dbi, sdb)))

        d2.request("continue", {"threadId": 1})
        wp_stop = d2.wait_event("stopped", timeout=10.0)
        check("DR0 data breakpoint pauses execution with reason 'data breakpoint'",
              wp_stop.get("body", {}).get("reason") == "data breakpoint",
              repr(wp_stop))

        # Resume into loop and test running-mode evaluate + REPL commands without pausing
        d2.request("setDataBreakpoints", {"breakpoints": []})
        d2.request("continue", {"threadId": 1})
        time.sleep(0.25)

        ev_run = d2.request("evaluate", {"expression": "secret + 3"})
        rep_hk = d2.request("evaluate", {"expression": ":hotkeys"})
        rep_help = d2.request("evaluate", {"expression": ":help"})
        check("running-mode evaluate & :hotkeys/:help REPL work without pausing",
              ev_run.get("success") is True and str(ev_run.get("body", {}).get("result", "")) == "80"
              and "^+K" in rep_hk.get("body", {}).get("result", "")
              and ":hooks" in rep_help.get("body", {}).get("result", ""),
              repr((ev_run, rep_hk)))

        d2.request("disconnect", {"terminateDebuggee": True})
    finally:
        d2.close()

    # 3. Co-Debugging: Hub speaks MCP on stdio + DAP over TCP simultaneously on the SAME session
    # Pick an ephemeral free loopback port first
    psock = socket.socket(socket.AF_INET, socket.SOCK_STREAM)
    psock.bind(("127.0.0.1", 0))
    dap_port = psock.getsockname()[1]
    psock.close()

    hub = HubClient(["--dap-tcp", f"127.0.0.1:{dap_port}"])
    try:
        dl = hub.tool("debug_launch", {
            "source": "x := 41\ny := x + 1\nLoop {\n    Sleep(40)\n}\n",
            "interpreter": "v2.1",
            "stop_on_entry": True,
            "headless": True,
        })
        sid = dl.get("sessionId", "")
        check("hub with --dap-tcp launches MCP debug session",
              dl.get("ok") is True and bool(sid),
              repr(dl))

        dap_tcp = DapClient.connect_tcp("127.0.0.1", dap_port, timeout=5.0)
        try:
            dap_tcp.request("initialize", {"adapterID": "ahk-mcp"})
            dap_tcp.wait_event("initialized")
            sess_rep = dap_tcp.request("ahk/listSessions")
            dap_tcp.request("attach", {"sessionId": sid})
            dap_tcp.request("configurationDone")
            st_ev = dap_tcp.wait_event("stopped", timeout=5.0)
            st_frames = dap_tcp.request("stackTrace", {"threadId": 1}).get("body", {}).get("stackFrames", [])

            # Both DAP and MCP inspect the SAME live paused session concurrently!
            mcp_vars = hub.tool("vars_get", {"session_id": sid})
            check("TCP DAP & MCP stdio co-debug the same live session concurrently",
                  any(s.get("sessionId") == sid for s in sess_rep.get("body", {}).get("sessions", []))
                  and st_ev.get("event") == "stopped" and len(st_frames) >= 1
                  and mcp_vars.get("ok") is True,
                  repr((sess_rep, st_ev, mcp_vars)))

            # Disconnecting Co-Debug TCP DAP MUST NOT kill the MCP session!
            dap_tcp.request("disconnect", {})
        finally:
            dap_tcp.close()

        time.sleep(0.15)
        after_disc = hub.tool("vars_get", {"session_id": sid})
        term = hub.tool("debug_terminate", {"session_id": sid})
        check("Co-Debug DAP disconnect preserves MCP session until MCP terminates it",
              after_disc.get("ok") is True and term.get("ok") is True,
              repr((after_disc, term)))
    finally:
        hub.close()
        for fn in os.listdir(tmp_dir):
            try:
                os.remove(os.path.join(tmp_dir, fn))
            except OSError:
                pass
        try:
            os.rmdir(tmp_dir)
        except OSError:
            pass

    print(f"DAP summary: {failures} failure(s)")
    sys.exit(1 if failures else 0)


if __name__ == "__main__":
    main()
