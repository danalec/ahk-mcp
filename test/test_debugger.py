"""Gate 2 & Gate 4 interactive DBGp + live-attach debugger, symbols, runtime_inspect, eval & call tests."""
import os
import subprocess
import sys
import tempfile
import time

HERE = os.path.dirname(os.path.abspath(__file__))
sys.path.insert(0, HERE)
from test_protocol import HubClient  # noqa: E402

DBG_V2 = (
    "#NoTrayIcon\n"
    "gvar := 10\n"
    "Add(a, b) {\n"
    "    sum := a + b\n"
    "    return sum\n"
    "}\n"
    "Main() {\n"
    "    obj := {k: 'hello', arr: [10, 20, 30]}\n"
    "    res := Add(3, 4)\n"
    "    FileAppend(res . '|' . obj.k . '|' . gvar, '*')\n"
    "}\n"
    "Main()\n"
)

DBG_V1 = (
    "#NoTrayIcon\n"
    "gvar := 10\n"
    "Main()\n"
    "return\n"
    "Add(a, b) {\n"
    "    sum := a + b\n"
    "    return sum\n"
    "}\n"
    "Main() {\n"
    "    global gvar\n"
    "    obj := {k: \"hello\"}\n"
    "    res := Add(3, 4)\n"
    "    FileAppend, % res \"|\" obj.k \"|\" gvar, *\n"
    "}\n"
)

EXC_V2 = (
    "#NoTrayIcon\n"
    "TryThrow() {\n"
    '    Throw Error("dbg-boom")\n'
    "}\n"
    "try {\n"
    "    TryThrow()\n"
    "}\n"
    'FileAppend("after", "*")\n'
)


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
    try:
        ver = c.tool("version")
        oracles = ver.get("oracles", {})

        # 1. Full stepping, breakpoint, nested object inspection, and live var_set on v2.1
        launch = c.tool("debug_launch", {"source": DBG_V2, "interpreter": "v2.1", "stop_on_entry": True})
        sid = launch.get("sessionId")
        check("launch stop_on_entry [v2.1]",
              launch.get("ok") is True and launch.get("state") == "paused"
              and launch.get("frame", {}).get("line") == 2,
              repr(launch))

        # Step over line 2 (gvar := 10) -> lands on line 12 (Main())
        s1 = c.tool("debug_step", {"session_id": sid, "mode": "over"})
        check("step over to Main() [v2.1]",
              s1.get("ok") is True and s1.get("frame", {}).get("line") == 12,
              repr(s1))

        # Step into Main() -> line 8 (obj := ...)
        s2 = c.tool("debug_step", {"session_id": sid, "mode": "into"})
        check("step into Main() [v2.1]",
              s2.get("ok") is True and s2.get("frame", {}).get("line") == 8
              and "Main" in s2.get("frame", {}).get("where", ""),
              repr(s2))

        # Set breakpoint on line 10 (FileAppend) and continue
        bp = c.tool("breakpoint_set", {"session_id": sid, "line": 10})
        check("breakpoint_set [v2.1]", bp.get("ok") is True and bp.get("id", 0) > 0, repr(bp))

        bplist = c.tool("breakpoint_list", {"session_id": sid})
        check("breakpoint_list [v2.1]",
              bplist.get("ok") is True and len(bplist.get("breakpoints", [])) == 1,
              repr(bplist))

        cont = c.tool("debug_continue", {"session_id": sid, "wait_ms": 5000})
        check("continue hits line 10 [v2.1]",
              cont.get("ok") is True and cont.get("paused") is True
              and cont.get("frame", {}).get("line") == 10,
              repr(cont))

        # Inspect locals + nested object + global
        vg = c.tool("vars_get", {"session_id": sid, "context": "all"})
        locals_map = {v["name"]: v for v in vg.get("locals", [])}
        globals_map = {v["name"]: v for v in vg.get("globals", [])}
        check("vars_get locals & objects [v2.1]",
              locals_map.get("res", {}).get("value") == "7"
              and locals_map.get("obj", {}).get("type") == "object"
              and locals_map.get("obj", {}).get("classname") == "Object"
              and globals_map.get("gvar", {}).get("value") == "10",
              repr(vg))

        # Mutate res -> 99 via var_set before FileAppend executes!
        vs = c.tool("var_set", {"session_id": sid, "name": "res", "value": "99", "type": "integer"})
        check("var_set live mutation [v2.1]", vs.get("ok") is True, repr(vs))

        cont2 = c.tool("debug_continue", {"session_id": sid, "wait_ms": 5000})
        term = c.tool("debug_terminate", {"session_id": sid})
        check("mutated var reflected in stdout [v2.1]",
              term.get("ok") is True and "99|hello|10" in term.get("output", ""),
              repr(term))

        # 2. Exception breakpoint test on v2.1
        el = c.tool("debug_launch", {"source": EXC_V2, "interpreter": "v2.1", "stop_on_entry": True})
        esid = el.get("sessionId")
        ebp = c.tool("breakpoint_set", {"session_id": esid, "type": "exception"})
        econt = c.tool("debug_continue", {"session_id": esid, "wait_ms": 5000})
        estk = c.tool("stack_get", {"session_id": esid})
        check("exception breakpoint pauses inside TryThrow [v2.1]",
              ebp.get("ok") is True and econt.get("paused") is True
              and any("TryThrow" in f.get("where", "") for f in estk.get("frames", [])),
              repr((ebp, econt, estk)))
        c.tool("debug_terminate", {"session_id": esid})

        # 3. Persistent timer script + async debug_pause
        timer_src = (
            "#NoTrayIcon\n"
            "ticks := 0\n"
            "OnTick() {\n"
            "    global ticks\n"
            "    ticks += 1\n"
            "}\n"
            "SetTimer(OnTick, 30)\n"
        )
        tl = c.tool("debug_launch", {"source": timer_src, "interpreter": "v2.1", "stop_on_entry": False})
        tsid = tl.get("sessionId")
        check("launch stop_on_entry=false running", tl.get("ok") is True and tl.get("state") == "running", repr(tl))
        time.sleep(0.25)
        tp = c.tool("debug_pause", {"session_id": tsid})
        tv = c.tool("vars_get", {"session_id": tsid, "context": "global", "name": "ticks"})
        ticks_val = int(tv.get("variable", {}).get("value", "0") or "0")
        check("async debug_pause on timer script",
              tp.get("ok") is True and ticks_val >= 1,
              f"tp={tp!r} tv={tv!r}")
        c.tool("debug_terminate", {"session_id": tsid})

        # 4. Cross-dialect & cross-arch smoke: v1, v2.1-x86, h-v1, h-v2
        for name in ["v2.1-x86", "v1", "h-v1", "h-v2"]:
            if name not in oracles:
                continue
            is_v1 = name in ("v1", "h-v1")
            src = DBG_V1 if is_v1 else DBG_V2
            bp_line = 13 if is_v1 else 10
            l = c.tool("debug_launch", {"source": src, "interpreter": name, "stop_on_entry": True})
            dsid = l.get("sessionId")
            ok_launch = l.get("ok") is True and l.get("state") == "paused"
            bp_r = c.tool("breakpoint_set", {"session_id": dsid, "line": bp_line})
            ct_r = c.tool("debug_continue", {"session_id": dsid, "wait_ms": 5000})
            st_r = c.tool("stack_get", {"session_id": dsid})
            check(f"debug breakpoint & stack [{name}]",
                  ok_launch and bp_r.get("ok") is True and ct_r.get("paused") is True
                  and ct_r.get("frame", {}).get("line") == bp_line
                  and any("Main" in f.get("where", "") for f in st_r.get("frames", [])),
                  repr((l, bp_r, ct_r, st_r)))
            c.tool("debug_terminate", {"session_id": dsid})

        # 5. Gate 4: symbols_list, runtime_inspect, eval & call (paused AND running)
        g4_src = (
            "#NoTrayIcon\n"
            "g_base := 40, hits := [11, 22, 33]\n"
            "Add(a, b) {\n"
            "    return a + b\n"
            "}\n"
            "Compute() {\n"
            "    local k := 2\n"
            "    res := Add(k, 5)\n"
            "    return res\n"
            "}\n"
            "out := Compute()\n"
            "FileAppend(out, \"*\")\n"
        )
        l4 = c.tool("debug_launch", {"source": g4_src, "interpreter": "v2.1", "stop_on_entry": True, "trace": True})
        s4 = l4.get("sessionId")
        bp4 = c.tool("breakpoint_set", {"session_id": s4, "line": 8})
        ct4 = c.tool("debug_continue", {"session_id": s4, "wait_ms": 5000})

        sym = c.tool("symbols_list", {"session_id": s4})
        gnames = {g.get("name", "").lower() for g in sym.get("globals", [])}
        fnames = {f.get("name", "").lower() for f in sym.get("functions", [])}
        check("symbols_list discovers files, globals, and functions",
              sym.get("ok") is True and len(sym.get("files", [])) >= 1
              and "g_base" in gnames and ("add" in fnames or "add" in gnames),
              f"files={len(sym.get('files', []))} funcs={len(fnames)} globals={len(gnames)}")

        ri = c.tool("runtime_inspect", {"session_id": s4, "aspect": "all"})
        check("runtime_inspect returns threads, guis, listLines, messages",
              ri.get("ok") is True
              and len(ri.get("osThreads", [])) >= 1
              and len(ri.get("guis", [])) >= 1
              and ri.get("messages", {}).get("attachMsgId", 0) > 0,
              repr(ri))

        ev_var = c.tool("eval", {"session_id": s4, "expr": "k"})
        ev_expr = c.tool("eval", {"session_id": s4, "expr": "g_base + 2 * 3"})
        ev_len = c.tool("eval", {"session_id": s4, "expr": "hits.Length"})
        ev_item = c.tool("eval", {"session_id": s4, "expr": "hits[1]"})
        call_paused = c.tool("call", {"session_id": s4, "func": "Add", "args": [19, 23]})
        check("eval var/expr, COM property/index & paused call [v2.1]",
              ev_var.get("ok") is True and str(ev_var.get("value")) == "2"
              and ev_expr.get("ok") is True and ev_expr.get("value") == 46
              and ev_len.get("ok") is True and str(ev_len.get("value")) == "3"
              and ev_item.get("ok") is True and str(ev_item.get("value")) == "11"
              and call_paused.get("ok") is True and call_paused.get("value") == 42,
              repr((ev_var, ev_expr, ev_len, ev_item, call_paused)))
        c.tool("debug_terminate", {"session_id": s4})

        # 6. Gate 4: External process live debug_attach -> call -> eval -> breakpoint -> debug_detach (target stays alive!)
        for name in ["v2.1", "v2.1-x86"]:
            if name not in oracles:
                continue
            exe = oracles[name]["path"]
            fd, ext_script = tempfile.mkstemp(prefix="ahk-attach-", suffix=".ahk")
            os.close(fd)
            with open(ext_script, "w", encoding="utf-8") as f:
                f.write(
                    "#NoTrayIcon\n"
                    "g_live := 123\n"
                    "MulAdd(a, b, c) {\n"
                    "    return a * b + c\n"
                    "}\n"
                    "tick_loop := 0\n"
                    "Loop {\n"
                    "    tick_loop := A_Index\n"
                    "    Sleep 30\n"
                    "}\n"
                )
            ext_proc = subprocess.Popen(
                [exe, "/ErrorStdOut", ext_script],
                stdout=subprocess.PIPE,
                stderr=subprocess.PIPE,
            )
            try:
                time.sleep(0.35)
                att = c.tool("debug_attach", {"pid": ext_proc.pid, "pause_on_attach": True, "trace": True})
                asid = att.get("sessionId")
                call_live = c.tool("call", {"session_id": asid, "func": "MulAdd", "args": [6, 7, 5]})
                ev_live = c.tool("eval", {"session_id": asid, "expr": "g_live + 1"})
                ri_live = c.tool("runtime_inspect", {"session_id": asid, "aspect": "guis"})
                det = c.tool("debug_detach", {"session_id": asid})
                time.sleep(0.15)
                alive_after = (ext_proc.poll() is None)
                check(f"live debug_attach, call, eval & debug_detach [{name}]",
                      att.get("ok") is True and att.get("dbgpConnected") is True
                      and call_live.get("ok") is True and call_live.get("value") == 47
                      and ev_live.get("ok") is True and ev_live.get("value") == 124
                      and len(ri_live.get("guis", [])) >= 1
                      and det.get("ok") is True and det.get("targetAlive") is True
                      and alive_after,
                      repr((att, call_live, ev_live, det, alive_after)))
            finally:
                try:
                    ext_proc.kill()
                    ext_proc.wait(timeout=3)
                except Exception:
                    pass
                try:
                    os.remove(ext_script)
                except OSError:
                    pass

        # 7. Gate 4: 100-call safepoint & eval stress on a live timer script
        stress_src = (
            "#NoTrayIcon\n"
            "counter := 77, hits := [11, 22, 33]\n"
            "Inc(x) {\n"
            "    return x + 1\n"
            "}\n"
            "Loop {\n"
            "    Sleep 10\n"
            "}\n"
        )
        sl = c.tool("debug_launch", {"source": stress_src, "interpreter": "v2.1", "stop_on_entry": False})
        ssid = sl.get("sessionId")
        for _ in range(25):
            rdy = c.tool("eval", {"session_id": ssid, "expr": "counter"})
            if rdy.get("ok") is True and rdy.get("value") == 77:
                break
            time.sleep(0.05)
        ok_stress = True
        for k in range(50):
            rc = c.tool("call", {"session_id": ssid, "func": "Inc", "args": [k]})
            re_ = c.tool("eval", {"session_id": ssid, "expr": "counter"})
            if not (rc.get("ok") and rc.get("value") == k + 1 and re_.get("ok") and re_.get("value") == 77):
                ok_stress = False
                break
        ev_rlen = c.tool("eval", {"session_id": ssid, "expr": "hits.Length"})
        ev_ritem = c.tool("eval", {"session_id": ssid, "expr": "hits[1]"})
        check("100 rapid running-mode call+eval safepoints & COM property/index [v2.1]",
              ok_stress and ev_rlen.get("ok") is True and ev_rlen.get("value") == 3
              and ev_ritem.get("ok") is True and ev_ritem.get("value") == 11,
              f"failed at k={k} rlen={ev_rlen} ritem={ev_ritem}")
        c.tool("debug_terminate", {"session_id": ssid})

        # Confirm all sessions cleaned up
        sess_after = c.tool("debug_sessions")
        check("all sessions terminated cleanly", len(sess_after.get("sessions", [])) == 0, repr(sess_after))
    finally:
        c.close()

    print(f"Debugger summary: {failures} failure(s)")
    return 1 if failures else 0


if __name__ == "__main__":
    sys.exit(main())
