"""AutoIt v3 backend: oracle discovery, Au3Check, run, debug_launch, eval,
call, and live debug_attach.

Proves the AutoIt backend against the real installed AutoIt3_x64.exe (the agent DLL
is loaded into a suspended interpreter and driven over the named pipe, exactly
like the AutoHotkey path). Skips cleanly when AutoIt is not installed.
"""
import os
import subprocess
import sys
import tempfile
import time

HERE = os.path.dirname(os.path.abspath(__file__))
sys.path.insert(0, HERE)
from test_protocol import HubClient  # noqa: E402

AUTOIT_OK = 'Local $x = 1 + 1\nConsoleWrite("au3-ok:" & $x & @CRLF)\n'
AUTOIT_BAD = 'Local $x = \nConsoleWrite("never")\n'
AUTOIT_LOOP = '#NoTrayIcon\nGlobal $gx = 7\nWhile 1\nSleep(100)\nWEnd\n'


def main():
    failures = 0

    def check(name, cond, detail=""):
        nonlocal failures
        if cond:
            print(f"PASS  {name}")
        else:
            failures += 1
            print(f"FAIL  {name}: {detail}")

    c = HubClient()
    attach_proc = None
    try:
        ver = c.tool("version")
        oracles = ver.get("oracles", {})
        if "autoit" not in oracles:
            print("SKIP  AutoIt interpreter not installed/discovered; nothing to prove")
            return 0
        au3_exe = oracles["autoit"].get("path", "")
        check("autoit oracle discovered", oracles["autoit"].get("bits") in (32, 64),
              repr(oracles.get("autoit")))

        # 1. Syntax check via Au3Check (out-of-process).
        good = c.tool("check", {"source": AUTOIT_OK, "interpreter": "autoit"})
        check("check valid AutoIt", good.get("ok") is True, repr(good))
        bad = c.tool("check", {"source": AUTOIT_BAD, "interpreter": "autoit"})
        check("check syntax error detected", bad.get("ok") is False and bad.get("line", 0) > 0,
              repr(bad))

        # 2. Run (load agent + /ErrorStdOut), capture ConsoleWrite output.
        run = c.tool("run", {"source": AUTOIT_OK, "interpreter": "autoit", "timeout_ms": 20000})
        check("run AutoIt captures output", run.get("ok") is True and "au3-ok:2" in run.get("output", ""),
              repr(run))

        # 3. Debug launch: load into a suspended interpreter, pipe hello, running state.
        launch = c.tool("debug_launch", {"source": AUTOIT_LOOP, "interpreter": "autoit",
                                         "stop_on_entry": False, "headless": True})
        sid = launch.get("sessionId")
        check("debug_launch AutoIt running", launch.get("ok") is True and launch.get("state") == "running",
              repr(launch))
        caps = launch.get("capabilities", {})
        check("AutoIt agent dialog shield capability", caps.get("iatDialogs") is True, repr(caps))

        if sid:
            # Wait for the interpreter to create its hidden window and pass the eval self-test.
            eval_ready = False
            for _ in range(20):
                time.sleep(0.3)
                rt = c.tool("runtime_inspect", {"session_id": sid})
                if rt.get("evalReady"):
                    eval_ready = True
                    break
            check("AutoIt main-thread safepoint fires", rt.get("safepointOk") is True, repr(rt))
            check("AutoIt eval self-test ready", eval_ready, repr(rt))

            ev = c.tool("eval", {"session_id": sid, "expr": "2 + 3"})
            check("eval AutoIt expression (2+3=5)", ev.get("ok") is True and str(ev.get("result")) == "5",
                  repr(ev))
            evs = c.tool("eval", {"session_id": sid, "expr": '"hello" & " world"'})
            check("eval AutoIt string concat", evs.get("ok") is True and evs.get("result") == "hello world",
                  repr(evs))
            call = c.tool("call", {"session_id": sid, "func": "StringUpper", "args": ["abc"]})
            check("call AutoIt builtin StringUpper", call.get("ok") is True and call.get("result") == "ABC",
                  repr(call))
            evarg = c.tool("eval", {"session_id": sid, "expr": "Eval('gx')"})
            check("eval reads AutoIt global via Eval()", evarg.get("ok") is True and str(evarg.get("result")) == "7",
                  repr(evarg))

            c.tool("trace_control", {"session_id": sid, "enabled": True, "clear": True})
            time.sleep(0.8)
            tr = c.tool("trace_read", {"session_id": sid, "maxEvents": 50})
            tr_lines = [e.get("line") for e in tr.get("events", [])]
            check("trace records AutoIt line events", tr.get("ok") is True and len(tr_lines) > 0
                  and any(l and l > 0 for l in tr_lines), repr(tr.get("totalHits")))
            c.tool("trace_control", {"session_id": sid, "enabled": False})

            # Interactive debugger: pause -> eval-while-paused -> step -> continue.
            pz = c.tool("debug_pause", {"session_id": sid})
            check("debug_pause AutoIt parks the script", pz.get("ok") is True and pz.get("paused") is True,
                  repr(pz))
            evp = c.tool("eval", {"session_id": sid, "expr": "2 + 3"})
            check("eval while paused (2+3=5)", evp.get("ok") is True and str(evp.get("result")) == "5",
                  repr(evp))
            stp = c.tool("debug_step", {"session_id": sid})
            check("debug_step AutoIt re-parks", stp.get("ok") is True and stp.get("paused") is True,
                  repr(stp))
            cnt = c.tool("debug_continue", {"session_id": sid})
            check("debug_continue AutoIt", cnt.get("ok") is True, repr(cnt))
            bp = c.tool("breakpoint_set", {"session_id": sid, "line": 4})
            check("breakpoint_set AutoIt", bp.get("ok") is True, repr(bp))
            bl = c.tool("breakpoint_list", {"session_id": sid})
            check("breakpoint_list AutoIt", bl.get("ok") is True and len(bl.get("breakpoints", [])) >= 1,
                  repr(bl))
            c.tool("breakpoint_remove", {"session_id": sid, "id": bp.get("id", 1)})

            term = c.tool("debug_terminate", {"session_id": sid})
            check("debug_terminate AutoIt", term.get("ok") is True, repr(term))

        # 3b. Data watchpoint on a buffer the script writes (DR1-DR3).
        wsrc = ('#NoTrayIcon\n'
                'Global $p = DllCall("kernel32.dll", "ptr", "GlobalAlloc", "uint", 0x40, "ulong_ptr", 8)[0]\n'
                'Global $t = DllStructCreate("uint64", $p)\n'
                'While 1\nDllStructSetData($t, 1, Random(0, 1000))\nSleep(50)\nWEnd\n')
        wl = c.tool("debug_launch", {"source": wsrc, "interpreter": "autoit",
                                     "stop_on_entry": False, "headless": True})
        wsid = wl.get("sessionId")
        if wsid:
            for _ in range(20):
                time.sleep(0.3)
                if c.tool("runtime_inspect", {"session_id": wsid}).get("evalReady"):
                    break
            pa = c.tool("eval", {"session_id": wsid, "expr": "Eval('p')"})
            try:
                addr = int(pa.get("result"), 16)
            except (TypeError, ValueError):
                addr = 0
            wp = c.tool("watchpoint_set", {"session_id": wsid, "address": addr, "size": 8, "mode": "write"})
            check("watchpoint_set AutoIt", wp.get("ok") is True, repr(wp))
            time.sleep(1.0)
            wrt = c.tool("runtime_inspect", {"session_id": wsid})
            check("watchpoint records writes", wrt.get("watchHits", 0) > 0, repr(wrt.get("watchHits")))
            c.tool("watchpoint_remove", {"session_id": wsid, "slot": wp.get("slot", 0)})
            c.tool("debug_terminate", {"session_id": wsid})

        # 4. Live attach to an already-running AutoIt process (pipe-only, no DBGp).
        if au3_exe and os.path.exists(au3_exe):
            tmp = tempfile.mkdtemp(prefix="ahk-autoit-attach-")
            script = os.path.join(tmp, "loop.au3")
            with open(script, "w", encoding="utf-8") as f:
                f.write(AUTOIT_LOOP)
            attach_proc = subprocess.Popen([au3_exe, script])
            time.sleep(1.5)
            att = c.tool("debug_attach", {"pid": attach_proc.pid, "suppress_dialogs": True})
            asid = att.get("sessionId")
            check("debug_attach AutoIt running", att.get("ok") is True and att.get("state") == "running",
                  repr(att))
            if asid:
                for _ in range(20):
                    time.sleep(0.3)
                    rt = c.tool("runtime_inspect", {"session_id": asid})
                    if rt.get("evalReady"):
                        break
                ev = c.tool("eval", {"session_id": asid, "expr": "6 * 7"})
                check("eval after AutoIt attach (6*7=42)", ev.get("ok") is True and str(ev.get("result")) == "42",
                      repr(ev))
                det = c.tool("debug_detach", {"session_id": asid})
                check("debug_detach AutoIt", det.get("ok") is True, repr(det))

        # 5. x86 backend (AutoIt3.exe). Pins the coerce-to-string calling-convention
        #    fix: coerce is thiscall (a0=result Var in ECX); calling it cdecl left the
        #    result Var untouched so integer eval returned an empty string.
        if "autoit-x86" in oracles:
            xlaunch = c.tool("debug_launch", {"source": AUTOIT_LOOP, "interpreter": "autoit-x86",
                                              "stop_on_entry": False, "headless": True})
            xsid = xlaunch.get("sessionId")
            check("debug_launch AutoIt x86 running", xlaunch.get("ok") is True
                  and xlaunch.get("state") == "running", repr(xlaunch))
            if xsid:
                xready = False
                xrt = {}
                for _ in range(20):
                    time.sleep(0.3)
                    xrt = c.tool("runtime_inspect", {"session_id": xsid})
                    if xrt.get("evalReady"):
                        xready = True
                        break
                check("AutoIt x86 eval self-test ready", xready, repr(xrt))
                xev = c.tool("eval", {"session_id": xsid, "expr": "2 + 3"})
                check("eval AutoIt x86 integer (2+3=5)", xev.get("ok") is True
                      and str(xev.get("result")) == "5", repr(xev))
                xsc = c.tool("eval", {"session_id": xsid, "expr": '"hello" & " world"'})
                check("eval AutoIt x86 string concat", xsc.get("ok") is True
                      and xsc.get("result") == "hello world", repr(xsc))
                xfl = c.tool("eval", {"session_id": xsid, "expr": "7 / 2"})
                check("eval AutoIt x86 float (7/2=3.5)", xfl.get("ok") is True
                      and str(xfl.get("result")) == "3.5", repr(xfl))
                xcall = c.tool("call", {"session_id": xsid, "func": "StringUpper", "args": ["abc"]})
                check("call AutoIt x86 builtin StringUpper", xcall.get("ok") is True
                      and xcall.get("result") == "ABC", repr(xcall))
                xg = c.tool("eval", {"session_id": xsid, "expr": "Eval('gx')"})
                check("eval AutoIt x86 global via Eval()", xg.get("ok") is True
                      and str(xg.get("result")) == "7", repr(xg))
                c.tool("trace_control", {"session_id": xsid, "enabled": True, "clear": True})
                time.sleep(0.8)
                xtr = c.tool("trace_read", {"session_id": xsid, "maxEvents": 50})
                xlines = [e.get("line") for e in xtr.get("events", [])]
                check("trace records AutoIt x86 line events", xtr.get("ok") is True
                      and len(xlines) > 0 and any(l and l > 0 for l in xlines),
                      repr(xtr.get("totalHits")))
                c.tool("trace_control", {"session_id": xsid, "enabled": False})
                # Interactive debugger mirrors the x64 order: pause -> eval-while-paused
                # -> step (from the paused state) -> continue -> breakpoints.
                xpz = c.tool("debug_pause", {"session_id": xsid})
                check("debug_pause AutoIt x86", xpz.get("ok") is True and xpz.get("paused") is True,
                      repr(xpz))
                xevp = c.tool("eval", {"session_id": xsid, "expr": "6 * 7"})
                check("eval while paused AutoIt x86 (6*7=42)", xevp.get("ok") is True
                      and str(xevp.get("result")) == "42", repr(xevp))
                xst = c.tool("debug_step", {"session_id": xsid})
                check("debug_step AutoIt x86 re-parks", xst.get("ok") is True
                      and xst.get("paused") is True, repr(xst))
                c.tool("debug_continue", {"session_id": xsid})
                xbp = c.tool("breakpoint_set", {"session_id": xsid, "line": 4})
                check("breakpoint_set AutoIt x86", xbp.get("ok") is True, repr(xbp))
                xbl = c.tool("breakpoint_list", {"session_id": xsid})
                check("breakpoint_list AutoIt x86", xbl.get("ok") is True
                      and len(xbl.get("breakpoints", [])) >= 1, repr(xbl))
                c.tool("breakpoint_remove", {"session_id": xsid, "id": xbp.get("id", 1)})
                c.tool("debug_terminate", {"session_id": xsid})

            # 5b. x86 data watchpoint (DR1-DR3) on a buffer the script writes.
            wxl = c.tool("debug_launch", {"source": wsrc, "interpreter": "autoit-x86",
                                          "stop_on_entry": False, "headless": True})
            wxsid = wxl.get("sessionId")
            if wxsid:
                for _ in range(20):
                    time.sleep(0.3)
                    if c.tool("runtime_inspect", {"session_id": wxsid}).get("evalReady"):
                        break
                wpa = c.tool("eval", {"session_id": wxsid, "expr": "Eval('p')"})
                try:
                    waddr = int(wpa.get("result"), 16)
                except (TypeError, ValueError):
                    waddr = 0
                xwp = c.tool("watchpoint_set", {"session_id": wxsid, "address": waddr,
                                                "size": 8, "mode": "write"})
                check("watchpoint_set AutoIt x86", xwp.get("ok") is True, repr(xwp))
                time.sleep(1.0)
                wxrt = c.tool("runtime_inspect", {"session_id": wxsid})
                check("watchpoint records writes AutoIt x86", wxrt.get("watchHits", 0) > 0,
                      repr(wxrt.get("watchHits")))
                c.tool("watchpoint_remove", {"session_id": wxsid, "slot": xwp.get("slot", 0)})
                c.tool("debug_terminate", {"session_id": wxsid})

            # 5c. Live attach to an already-running 32-bit AutoIt3.exe.
            xau3 = oracles["autoit-x86"].get("path", "")
            if xau3 and os.path.exists(xau3):
                xtmp = tempfile.mkdtemp(prefix="ahk-autoit-x86-attach-")
                xscript = os.path.join(xtmp, "loop.au3")
                with open(xscript, "w", encoding="utf-8") as f:
                    f.write(AUTOIT_LOOP)
                xproc = subprocess.Popen([xau3, xscript])
                try:
                    time.sleep(1.5)
                    xatt = c.tool("debug_attach", {"pid": xproc.pid, "suppress_dialogs": True})
                    xasid = xatt.get("sessionId")
                    check("debug_attach AutoIt x86 running", xatt.get("ok") is True
                          and xatt.get("state") == "running", repr(xatt))
                    if xasid:
                        for _ in range(20):
                            time.sleep(0.3)
                            if c.tool("runtime_inspect", {"session_id": xasid}).get("evalReady"):
                                break
                        xae = c.tool("eval", {"session_id": xasid, "expr": "6 * 7"})
                        check("eval after AutoIt x86 attach (6*7=42)", xae.get("ok") is True
                              and str(xae.get("result")) == "42", repr(xae))
                        c.tool("debug_detach", {"session_id": xasid})
                finally:
                    try:
                        xproc.terminate()
                        xproc.wait(timeout=5)
                    except Exception:
                        pass
    finally:
        if attach_proc is not None:
            try:
                attach_proc.terminate()
                attach_proc.wait(timeout=5)
            except Exception:
                pass
        c.close()

    print(f"\nAutoIt module: {'PASS' if failures == 0 else 'FAIL'} ({failures} failures)")
    return 1 if failures else 0


if __name__ == "__main__":
    sys.exit(main())
