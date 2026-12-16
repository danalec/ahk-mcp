"""Keysharp backend: oracle discovery, --validate check, run,
debug_launch over Keysharp's native DBGp, the CLR bridge (runtime_inspect /
symbols_list), and live debug_attach via Keysharp --attach.

Proves the Keysharp backend against the real sibling Keysharp build (the agent
DLL is loaded and brings up the managed bridge through hostfxr; breakpoints,
stepping and variables ride Keysharp's own /Debug DBGp interface). Skips cleanly
when no Keysharp build is discovered.
"""
import os
import subprocess
import sys
import time
import ctypes
from ctypes import wintypes

HERE = os.path.dirname(os.path.abspath(__file__))
sys.path.insert(0, HERE)
from test_protocol import HubClient  # noqa: E402


def _send_key(vk):
    """Load a key press+release via SendInput (x64 INPUT is 40 bytes)."""
    ULONG_PTR = ctypes.c_size_t

    class KEYBDINPUT(ctypes.Structure):
        _fields_ = [("wVk", wintypes.WORD), ("wScan", wintypes.WORD), ("dwFlags", wintypes.DWORD),
                    ("time", wintypes.DWORD), ("dwExtraInfo", ULONG_PTR)]

    class IU(ctypes.Union):
        _fields_ = [("ki", KEYBDINPUT), ("pad", ctypes.c_byte * 32)]

    class INPUT(ctypes.Structure):
        _fields_ = [("type", wintypes.DWORD), ("u", IU)]

    arr = (INPUT * 2)()
    arr[0].type = 1
    arr[0].u.ki.wVk = vk
    arr[1].type = 1
    arr[1].u.ki.wVk = vk
    arr[1].u.ki.dwFlags = 2  # KEYEVENTF_KEYUP
    return ctypes.windll.user32.SendInput(2, arr, ctypes.sizeof(INPUT))

KS_OK = '#ErrorStdOut\n#SingleInstance Off\nx := 1 + 1\nFileAppend("ks-ok:" x, "*")\n'
KS_BAD = '#ErrorStdOut\n#SingleInstance Off\nx := (1 +\nFileAppend("never", "*")\n'
KS_DBG = ('#ErrorStdOut\n#SingleInstance Off\n'
          'Add(x, y) {\n    return x + y\n}\n'
          'a := 1\nb := 2\nc := Add(a, b)\nFileAppend("dbg:" c, "*")\n')
KS_EXC = ('#ErrorStdOut\n#SingleInstance Off\n'
          'try {\n    throw Error("boom")\n}\nFileAppend("after", "*")\n')
KS_LOOP = '#ErrorStdOut\n#SingleInstance Off\nLoop {\n    Sleep(50)\n}\n'
KS_MSGBOX = '#ErrorStdOut\n#SingleInstance Off\nMsgBox("should be suppressed")\nFileAppend("after-msgbox", "*")\n'
KS_WARN = '#SingleInstance Off\nx := no_such_var_xyz\nFileAppend("after-warning", "*")\n'
KS_EVAL_RUN = '#ErrorStdOut\n#SingleInstance Off\ng_count := 42\nLoop {\n    Sleep(50)\n}\n'
KS_GUI = '#SingleInstance Off\ng := Gui()\ng.Add("Text",, "hello-mcp")\ng.Show()\nSleep(3000)\n'
KS_DIFF = '#ErrorStdOut\n#SingleInstance Off\na := 1\nb := 2\nc := a + b\nFileAppend("sum:" c, "*")\n'
KS_WATCH = '#ErrorStdOut\n#SingleInstance Off\ng_watch := 0\nLoop {\n    g_watch += 1\n    Sleep(50)\n}\n'
KS_HOT = ('#ErrorStdOut\n#SingleInstance Off\n'
          'g_hot := 0\n'
          'Sleep(6000)\n'
          'Loop {\n    g_hot += 1\n}\n')
KS_HOOKS = ('#ErrorStdOut\n#SingleInstance Off\n'
            'g_hk_hits := 0\n'
            'g_ll_hits := 0\n'
            'OnHk(Name) {\n'
            '    global g_hk_hits\n'
            '    g_hk_hits += 1\n'
            '}\n'
            'OnLl(Name) {\n'
            '    global g_ll_hits\n'
            '    g_ll_hits += 1\n'
            '}\n'
            'Hotkey("^+k", OnHk)\n'
            'Hotkey("$^+j", OnLl)\n'
            'Loop {\n'
            '    Sleep(50)\n'
            '}\n')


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
        if "keysharp" not in oracles:
            print("SKIP  Keysharp build not discovered; nothing to prove")
            return 0
        ks_exe = oracles["keysharp"].get("path", "")
        check("keysharp oracle discovered", oracles["keysharp"].get("bits") in (32, 64),
              repr(oracles.get("keysharp")))

        # 1. Compile check via --validate (out-of-process, no execution).
        good = c.tool("check", {"source": KS_OK, "interpreter": "keysharp"})
        check("check valid Keysharp", good.get("ok") is True, repr(good))
        bad = c.tool("check", {"source": KS_BAD, "interpreter": "keysharp"})
        check("check compile error detected", bad.get("ok") is False and bad.get("line", 0) > 0,
              repr(bad))

        # 2. Run (load agent + /ErrorStdOut), capture FileAppend output.
        run = c.tool("run", {"source": KS_OK, "interpreter": "keysharp", "timeout_ms": 60000})
        check("run Keysharp captures output", run.get("ok") is True and "ks-ok:2" in run.get("output", ""),
              repr(run))

        # 2b. Dialog shield: script MsgBox reaches user32 via P/Invoke (bypasses the
        #     IAT); the inline trampoline must suppress it so the script continues.
        dlg = c.tool("run", {"source": KS_MSGBOX, "interpreter": "keysharp", "timeout_ms": 30000})
        check("MsgBox suppressed, script continues",
              dlg.get("ok") is True and not dlg.get("hung") and "after-msgbox" in dlg.get("output", ""),
              repr(dlg))
        # The inline hook intercepts the real MessageBoxW: the captured dialog carries
        # the actual MsgBox text and the chosen button (IDOK=1). Without the hook a
        # different dialog is captured, so this discriminates the trampoline.
        check("MsgBox intercepted with real text + IDOK",
              any(d.get("raw") == "should be suppressed" and d.get("button") == 1
                  for d in dlg.get("dialogs", [])),
              repr(dlg.get("dialogs")))

        # 2c. Error/warning form shield: a custom WinForms dialog (not MessageBox), shown
        #     by ErrorDialog.Run. Headless the JITted-body hook returns Continue, so the
        #     script runs past the warning instead of blocking on the modal form.
        warn = c.tool("run", {"source": KS_WARN, "interpreter": "keysharp", "timeout_ms": 20000})
        check("error-form shield suppresses warning dialog",
              warn.get("ok") is True and not warn.get("hung") and "after-warning" in warn.get("output", ""),
              repr(warn))

        # 3. Debug launch: native DBGp entry break + loaded CLR bridge.
        launch = c.tool("debug_launch", {"source": KS_DBG, "interpreter": "keysharp",
                                         "stop_on_entry": True, "headless": True})
        sid = launch.get("sessionId")
        check("debug_launch Keysharp paused at entry",
              launch.get("ok") is True and launch.get("state") == "paused", repr(launch))
        caps = launch.get("capabilities", {})
        check("Keysharp agent dialog shield capability", caps.get("iatDialogs") is True, repr(caps))

        if sid:
            # The bridge waits for Script.TheScript; poll until it reports ready.
            rt = {}
            bridge_ready = False
            for _ in range(40):
                time.sleep(0.3)
                rt = c.tool("runtime_inspect", {"session_id": sid})
                if rt.get("bridgeReady"):
                    bridge_ready = True
                    break
            check("runtime_inspect reports Keysharp", rt.get("runtime") == "Keysharp", repr(rt))
            check("CLR bridge ready (hostfxr load + ping)", bridge_ready, repr(rt))
            check("bridge sees the script path", bool(rt.get("scriptPath")), repr(rt))
            check("debug instrumentation recognised", rt.get("instrumented") is True, repr(rt))

            # 4. DBGp parity: step, stack, variables, line breakpoint.
            s1 = c.tool("debug_step", {"session_id": sid, "mode": "over"})
            check("debug_step over stops", s1.get("ok") is True and s1.get("state") == "paused",
                  repr(s1))
            stk = c.tool("stack_get", {"session_id": sid})
            check("stack_get returns frames", stk.get("ok") is True and len(stk.get("frames", [])) >= 1,
                  repr(stk))
            cont = c.tool("debug_continue", {"session_id": sid, "wait_ms": 8000})
            check("debug_continue runs to exit or break", cont.get("ok") is True, repr(cont))

            # Relaunch for the breakpoint + variable pass (previous run may have exited).
            l2 = c.tool("debug_launch", {"source": KS_DBG, "interpreter": "keysharp",
                                         "stop_on_entry": True, "headless": True})
            s2 = l2.get("sessionId")
            check("second debug_launch paused", l2.get("ok") is True and l2.get("state") == "paused",
                  repr(l2))
            if s2:
                bp = c.tool("breakpoint_set", {"session_id": s2, "line": 8})
                check("breakpoint_set line 8", bp.get("ok") is True, repr(bp))
                c2 = c.tool("debug_continue", {"session_id": s2, "wait_ms": 8000})
                check("continue stops at line breakpoint",
                      c2.get("ok") is True and c2.get("state") == "paused", repr(c2))
                stk2 = c.tool("stack_get", {"session_id": s2})
                frames2 = stk2.get("frames", [])
                check("breakpoint stop is at line 8",
                      bool(frames2) and frames2[0].get("line") == 8, repr(stk2))
                vs = c.tool("var_set", {"session_id": s2, "name": "c", "value": "99", "type": "integer"})
                check("var_set while paused", vs.get("ok") is True, repr(vs))
                vb = c.tool("vars_get", {"session_id": s2, "name": "c"})
                check("var_set read back (c == 99)",
                      vb.get("ok") is True and str(vb.get("variable", {}).get("value")) == "99", repr(vb))
                si = c.tool("debug_step", {"session_id": s2, "mode": "into"})
                sti = c.tool("stack_get", {"session_id": s2})
                fi = sti.get("frames", [])
                check("step into enters Add",
                      si.get("ok") is True and bool(fi)
                      and ("Add" in str(fi[0].get("where", "")) or fi[0].get("line") == 4),
                      repr(sti))
                so = c.tool("debug_step", {"session_id": s2, "mode": "out"})
                sto = c.tool("stack_get", {"session_id": s2})
                fo = sto.get("frames", [])
                check("step out returns to caller line 8",
                      so.get("ok") is True and bool(fo) and fo[0].get("line") == 8, repr(sto))
                sym = c.tool("symbols_list", {"session_id": s2})
                names = [s.get("name") for s in sym.get("symbols", [])]
                check("symbols_list via bridge lists Add",
                      sym.get("ok") is True and "Add" in names, repr(sym))
                check("symbols_list includes builtin catalogue",
                      "StrLen" in names and "MsgBox" in names, repr(names[:20]))
                ev = c.tool("eval", {"session_id": s2, "expr": "2 + 3"})
                check("eval paused expression (2+3=5)",
                      ev.get("ok") is True and str(ev.get("result")) == "5", repr(ev))
                evg = c.tool("eval", {"session_id": s2, "expr": "a + b"})
                check("eval paused reads live globals (a+b=3)",
                      evg.get("ok") is True and str(evg.get("result")) == "3", repr(evg))
                evf = c.tool("eval", {"session_id": s2, "expr": "Add(2, 3)"})
                check("eval paused calls script function (Add=5)",
                      evf.get("ok") is True and str(evf.get("result")) == "5", repr(evf))
                call = c.tool("call", {"session_id": s2, "func": "Add", "args": [20, 22]})
                check("call paused script function (Add(20,22)=42)",
                      call.get("ok") is True and str(call.get("result")) == "42", repr(call))
                evfloat = c.tool("eval", {"session_id": s2, "expr": "3.0 / 2"})
                check("eval float (3.0/2=1.5)",
                      evfloat.get("ok") is True and str(evfloat.get("result")) == "1.5", repr(evfloat))
                evarr = c.tool("eval", {"session_id": s2, "expr": "[1, 2, 3].Length"})
                check("eval array member ([1,2,3].Length=3)",
                      evarr.get("ok") is True and str(evarr.get("result")) == "3", repr(evarr))
                evunset = c.tool("eval", {"session_id": s2, "expr": "no_such_var_xyz"})
                check("eval unset var graceful (undefined, no crash)",
                      evunset.get("ok") is True and evunset.get("type") == "undefined", repr(evunset))
                evthrow = c.tool("eval", {"session_id": s2, "expr": "Integer('abc')"})
                check("eval throwing expr errors gracefully", evthrow.get("ok") is False, repr(evthrow))
                callq = c.tool("call", {"session_id": s2, "func": "StrLen", "args": ['a"b`c']})
                check("call string arg with quote+backtick (StrLen=5)",
                      callq.get("ok") is True and str(callq.get("result")) == "5", repr(callq))
                term = c.tool("debug_terminate", {"session_id": s2})
                check("debug_terminate Keysharp", term.get("ok") is True, repr(term))
            if sid:
                c.tool("debug_terminate", {"session_id": sid})

            # 4b. Exception breakpoint (caught throw stops with reason exception).
            l3 = c.tool("debug_launch", {"source": KS_EXC, "interpreter": "keysharp",
                                         "stop_on_entry": True, "headless": True})
            s3 = l3.get("sessionId")
            check("exception-script launch paused", l3.get("ok") is True and l3.get("state") == "paused",
                  repr(l3))
            if s3:
                ebp = c.tool("breakpoint_set", {"session_id": s3, "type": "exception"})
                check("breakpoint_set exception", ebp.get("ok") is True, repr(ebp))
                ec = c.tool("debug_continue", {"session_id": s3, "wait_ms": 8000})
                check("continue stops on exception",
                      ec.get("ok") is True and ec.get("state") == "paused", repr(ec))
                c.tool("debug_terminate", {"session_id": s3})

            # 4c. Eval while the script RUNS (marshalled to the script thread).
            l4 = c.tool("debug_launch", {"source": KS_EVAL_RUN, "interpreter": "keysharp",
                                         "stop_on_entry": False, "headless": True})
            s4 = l4.get("sessionId")
            check("running-script launch", l4.get("ok") is True and l4.get("state") == "running", repr(l4))
            if s4:
                for _ in range(40):
                    time.sleep(0.3)
                    rt4 = c.tool("runtime_inspect", {"session_id": s4})
                    if rt4.get("bridgeReady"):
                        break
                time.sleep(0.5)
                evr = c.tool("eval", {"session_id": s4, "expr": "g_count * 2"})
                check("eval running reads live global (g_count*2=84)",
                      evr.get("ok") is True and str(evr.get("result")) == "84", repr(evr))
                c.tool("debug_terminate", {"session_id": s4})

            # 4d. Key history: independent WH_KEYBOARD_LL hook. Input must be on the
            #     session's desktop, so this runs non-headless (interactive).
            l5 = c.tool("debug_launch", {"source": KS_LOOP, "interpreter": "keysharp",
                                         "stop_on_entry": False, "headless": False})
            s5 = l5.get("sessionId")
            check("key-history session running", l5.get("ok") is True and l5.get("state") == "running",
                  repr(l5))
            if s5:
                for _ in range(40):
                    time.sleep(0.3)
                    rt5 = c.tool("runtime_inspect", {"session_id": s5})
                    if rt5.get("bridgeReady"):
                        break
                c.tool("key_history", {"session_id": s5, "action": "clear"})
                time.sleep(0.3)
                _send_key(0x41)  # A
                _send_key(0x42)  # B
                time.sleep(0.8)
                kh = c.tool("key_history", {"session_id": s5, "action": "read", "maxEvents": 50})
                events = [(e.get("key"), e.get("type")) for e in kh.get("events", [])]
                check("key_history hook installed", kh.get("hookInstalled") is True, repr(kh))
                check("key_history captures synthetic keys",
                      ("A", "down") in events and ("B", "down") in events, repr(events))
                c.tool("debug_terminate", {"session_id": s5})

            # 4e. Managed line trace: inline hook of the JITted DebugCheckpoint.Hit body.
            l6 = c.tool("debug_launch", {"source": KS_EVAL_RUN, "interpreter": "keysharp",
                                         "stop_on_entry": False, "headless": True})
            s6 = l6.get("sessionId")
            check("trace session running", l6.get("ok") is True and l6.get("state") == "running", repr(l6))
            if s6:
                for _ in range(40):
                    time.sleep(0.3)
                    rt6 = c.tool("runtime_inspect", {"session_id": s6})
                    if rt6.get("bridgeReady"):
                        break
                time.sleep(1.5)
                tr = c.tool("runtime_inspect", {"session_id": s6, "aspect": "trace"})
                tev = tr.get("events", [])
                check("trace hook installed", tr.get("hookInstalled") is True, repr(tr))
                check("trace captures statement checkpoints",
                      tr.get("count", 0) > 0 and any(e.get("line", 0) > 0 for e in tev), repr(tr.get("count")))
                check("trace resolves source file", any(e.get("file") for e in tev), repr(tev[:2]))
                ml = c.tool("modules_list", {"session_id": s6})
                mnames = [m.get("name", "").lower() for m in ml.get("modules", [])]
                anames = [a.get("name") for a in ml.get("assemblies", [])]
                check("modules_list native modules (coreclr)",
                      ml.get("ok") is True and any("coreclr" in n for n in mnames), repr(len(mnames)))
                check("modules_list managed assemblies (Keysharp.Core)",
                      "Keysharp.Core" in anames, repr(len(anames)))
                exe_base = next((m.get("base") for m in ml.get("modules", [])
                                 if m.get("name", "").lower() == "keysharp.exe"), None)
                if exe_base:
                    mr = c.tool("memory_read", {"session_id": s6, "address": exe_base, "size": 2})
                    check("memory_read at exe base (MZ header)",
                          mr.get("ok") is True and mr.get("hex", "").lower() == "4d5a", repr(mr))
                pg = c.tool("profile_get", {"session_id": s6})
                hot = pg.get("hotspots", [])
                check("profile_get hotspots from trace",
                      pg.get("ok") is True and any(h.get("hits", 0) > 0 and h.get("line", 0) > 0 for h in hot),
                      repr(hot[:3]))
                c.tool("debug_terminate", {"session_id": s6})

            # 4f. gui_render: memory-only GUI. A WinForms Gui.Show() is suppressed headless
            #     via the inline user32 ShowWindow hook (render_gui=False).
            l7 = c.tool("debug_launch", {"source": KS_GUI, "interpreter": "keysharp",
                                         "stop_on_entry": False, "headless": True, "render_gui": False})
            s7 = l7.get("sessionId")
            check("gui session running", l7.get("ok") is True and l7.get("state") == "running", repr(l7))
            if s7:
                for _ in range(40):
                    time.sleep(0.3)
                    rt7 = c.tool("runtime_inspect", {"session_id": s7})
                    if rt7.get("bridgeReady"):
                        break
                time.sleep(2)
                guis = c.tool("gui_render", {"session_id": s7, "action": "list"})
                gl = guis.get("guis", [])
                check("gui_render suppresses script Gui (memory-only)",
                      guis.get("ok") is True
                      and any(g.get("suppressedShow") and ".ahk" in g.get("title", "") for g in gl),
                      repr([g for g in gl if g.get("suppressedShow")]))
                cfg = c.tool("gui_render", {"session_id": s7, "action": "configure", "render_gui": True})
                check("gui_render configure render_gui", cfg.get("ok") is True and cfg.get("renderGui") is True,
                      repr(cfg.get("renderGui")))
                c.tool("debug_terminate", {"session_id": s7})

            # 4g. diff_trace: two identical Keysharp runs capture the line trace (via /Debug
            #     instrumentation + inline ExitProcess flush) and show no divergence.
            dt = c.tool("diff_trace", {"interp_a": "keysharp", "interp_b": "keysharp",
                                       "source": KS_DIFF, "timeout_ms": 25000})
            sa, sb = dt.get("sideA", {}), dt.get("sideB", {})
            check("diff_trace runs both sides", dt.get("ok") is True and sa.get("started") and sb.get("started"),
                  repr(dt.get("ok")))
            check("diff_trace captures line events",
                  sa.get("eventCount", 0) > 0 and sb.get("eventCount", 0) > 0,
                  repr((sa.get("eventCount"), sb.get("eventCount"))))
            check("diff_trace identical runs no divergence",
                  dt.get("divergence", {}).get("diverged") is False
                  and dt.get("equivalentOutput") is True, repr(dt.get("divergence")))

            # 4h. Hardware watchpoint on a managed global (static-field address via ldsflda).
            l8 = c.tool("debug_launch", {"source": KS_WATCH, "interpreter": "keysharp",
                                         "stop_on_entry": False, "headless": True})
            s8 = l8.get("sessionId")
            check("watchpoint session running", l8.get("ok") is True and l8.get("state") == "running", repr(l8))
            if s8:
                for _ in range(40):
                    time.sleep(0.3)
                    rt8 = c.tool("runtime_inspect", {"session_id": s8})
                    if rt8.get("bridgeReady"):
                        break
                time.sleep(1)
                wp = c.tool("watchpoint_set", {"session_id": s8, "var": "g_watch", "mode": "write"})
                check("watchpoint_set on managed global",
                      wp.get("ok") is True and wp.get("slot", -1) >= 0 and wp.get("address"),
                      repr(wp))
                time.sleep(1.5)  # script keeps writing g_watch under the DR0 watchpoint
                alive = c.tool("runtime_inspect", {"session_id": s8})
                check("script survives watchpoint hits", alive.get("ok") is True, repr(alive.get("ok")))
                rm = c.tool("watchpoint_remove", {"session_id": s8, "slot": wp.get("slot", 0)})
                check("watchpoint_remove", rm.get("ok") is True, repr(rm))
                c.tool("debug_terminate", {"session_id": s8})

            # 4i. timeline / speedscope export rides on the Keysharp line trace.
            l9 = c.tool("debug_launch", {"source": KS_EVAL_RUN, "interpreter": "keysharp",
                                         "stop_on_entry": False, "headless": True})
            s9 = l9.get("sessionId")
            if s9:
                for _ in range(40):
                    time.sleep(0.3)
                    rt9 = c.tool("runtime_inspect", {"session_id": s9})
                    if rt9.get("bridgeReady"):
                        break
                time.sleep(1.5)
                import tempfile
                out_path = os.path.join(tempfile.mkdtemp(prefix="ahk-ks-export-"), "trace.speedscope.json")
                ex = c.tool("trace_export", {"session_id": s9, "format": "speedscope", "output_path": out_path})
                check("trace_export speedscope from Keysharp trace",
                      ex.get("ok") is True and os.path.exists(out_path) and os.path.getsize(out_path) > 0,
                      repr(ex.get("ok")) + " " + out_path)
                c.tool("debug_terminate", {"session_id": s9})

            # 4j. Eval module reclaim: each eval runtime-imports a reopened __Main
            #     module; the bridge reclaims it from Keysharp's unit registry after
            #     the thunk runs, so the module list does not grow with eval use.
            l10 = c.tool("debug_launch", {"source": KS_EVAL_RUN, "interpreter": "keysharp",
                                          "stop_on_entry": False, "headless": True})
            s10 = l10.get("sessionId")
            check("eval-reclaim session running",
                  l10.get("ok") is True and l10.get("state") == "running", repr(l10))
            if s10:
                rt10 = {}
                for _ in range(40):
                    time.sleep(0.3)
                    rt10 = c.tool("runtime_inspect", {"session_id": s10})
                    if rt10.get("bridgeReady"):
                        break
                base_mods = len(rt10.get("modules", []))
                base_reclaims = rt10.get("evalReclaims", 0)
                base_unloaded = rt10.get("evalUnloaded", 0)
                base_asms = len(c.tool("modules_list", {"session_id": s10}).get("assemblies", []))
                exprs = ["g_count * 2", "g_count + 1", "StrLen('abcd')", "[1,2,3].Length"]
                results = []
                all_ok = True
                for ex in exprs:
                    ev = c.tool("eval", {"session_id": s10, "expr": ex})
                    results.append((ev.get("ok"), ev.get("result")))
                    if ev.get("ok") is not True:
                        all_ok = False
                check("eval still evaluates after reclaims",
                      all_ok and str(results[0][1]) == "84" and str(results[1][1]) == "43"
                      and str(results[2][1]) == "4" and str(results[3][1]) == "3", repr(results))
                after = c.tool("runtime_inspect", {"session_id": s10})
                after_asms = len(c.tool("modules_list", {"session_id": s10}).get("assemblies", []))
                check("eval reclaims reopened module (unit list does not grow)",
                      len(after.get("modules", [])) == base_mods
                      and after.get("evalReclaims", 0) >= base_reclaims + len(exprs),
                      repr((len(after.get("modules", [])), base_mods, after.get("evalReclaims"))))
                check("eval unloads collectible AssemblyLoadContext (AppDomain assembly count stays flat)",
                      after.get("evalUnloaded", 0) >= base_unloaded + len(exprs)
                      and after_asms <= base_asms,
                      repr((after.get("evalUnloaded"), base_unloaded, after_asms, base_asms)))
                # Referencing an unknown global makes the reopened module declare a
                # name; that module is kept (the name stays visible), and later evals
                # still reclaim.
                kev = c.tool("eval", {"session_id": s10, "expr": "no_such_eval_global_xyz + 1"})
                kept = c.tool("runtime_inspect", {"session_id": s10})
                kept_asms = len(c.tool("modules_list", {"session_id": s10}).get("assemblies", []))
                check("eval keeps a module that declares a new name",
                      kept.get("evalKept", 0) >= 1
                      and len(kept.get("modules", [])) == base_mods + 1
                      and "no_such_eval_global_xyz" in str(kept.get("evalLastSkipped", "")),
                      repr((kev.get("ok"), kept.get("evalKept"), len(kept.get("modules", [])),
                            kept.get("evalLastSkipped"))))
                kread = c.tool("eval", {"session_id": s10, "expr": "IsSet(no_such_eval_global_xyz)"})
                kept2 = c.tool("runtime_inspect", {"session_id": s10})
                kept2_asms = len(c.tool("modules_list", {"session_id": s10}).get("assemblies", []))
                check("kept eval context stays alive and readable",
                      kread.get("ok") is True and str(kread.get("result")) == "0"
                      and kept2_asms <= kept_asms
                      and kept2.get("evalUnloaded", 0) > kept.get("evalUnloaded", 0),
                      repr((kread, kept2_asms, kept_asms, kept2.get("evalUnloaded"), kept.get("evalUnloaded"))))
                evn = c.tool("eval", {"session_id": s10, "expr": "g_count + 5"})
                fin = c.tool("runtime_inspect", {"session_id": s10})
                fin_asms = len(c.tool("modules_list", {"session_id": s10}).get("assemblies", []))
                check("eval reclaim continues with a kept module present",
                      evn.get("ok") is True and str(evn.get("result")) == "47"
                      and len(fin.get("modules", [])) == len(kept2.get("modules", []))
                      and fin.get("evalReclaims", 0) > kept2.get("evalReclaims", 0)
                      and fin.get("evalUnloaded", 0) > kept2.get("evalUnloaded", 0)
                      and fin_asms <= kept2_asms,
                      repr((evn, len(fin.get("modules", [])), fin.get("evalReclaims"),
                            fin.get("evalUnloaded"), fin_asms, kept2_asms)))
                c.tool("debug_terminate", {"session_id": s10})

            # 4k. Trace tiering: the bridge resolves the precode through the
            #     call-counting stub / jump thunk to the current JITted body. The
            #     Debug oracle has JIT optimizations disabled (no promotion), so the
            #     promotion re-hook is proven against the Release build when present.
            l11 = c.tool("debug_launch", {"source": KS_EVAL_RUN, "interpreter": "keysharp",
                                          "stop_on_entry": False, "headless": True})
            s11 = l11.get("sessionId")
            if s11:
                for _ in range(40):
                    time.sleep(0.3)
                    rt11 = c.tool("runtime_inspect", {"session_id": s11})
                    if rt11.get("bridgeReady"):
                        break
                tt = c.tool("runtime_inspect", {"session_id": s11, "aspect": "trace_target"})
                check("trace target resolved to current body (precode chain)",
                      tt.get("hookInstalled") is True and tt.get("matches") is True
                      and bool(tt.get("currentBody"))
                      and tt.get("hookTarget") == tt.get("currentBody"), repr(tt))
                c.tool("debug_terminate", {"session_id": s11})
            rel_exe = ks_exe.replace("\\bin\\Debug\\", "\\bin\\Release\\") if "\\bin\\Debug\\" in ks_exe else ""
            if rel_exe and rel_exe != ks_exe and os.path.exists(rel_exe):
                swap = c.tool("oracle_config", {"action": "set", "oracle": "keysharp", "path": rel_exe})
                if swap.get("ok") is not True:
                    print("SKIP  trace tier promotion rehook (oracle_config mutation refused)")
                    rel_exe = ""
            if rel_exe and rel_exe != ks_exe and os.path.exists(rel_exe):
                try:
                    l12 = c.tool("debug_launch", {"source": KS_HOT, "interpreter": "keysharp",
                                                  "stop_on_entry": False, "headless": True})
                    s12 = l12.get("sessionId")
                    check("Release tier session running",
                          l12.get("ok") is True and l12.get("state") == "running", repr(l12))
                    if s12:
                        for _ in range(40):
                            time.sleep(0.3)
                            rt12 = c.tool("runtime_inspect", {"session_id": s12})
                            if rt12.get("bridgeReady"):
                                break
                        first = c.tool("runtime_inspect", {"session_id": s12, "aspect": "trace_target"})
                        check("Release trace hook installed before promotion",
                              first.get("hookInstalled") is True and first.get("matches") is True,
                              repr(first))
                        promoted = None
                        first_target = first.get("hookTarget")
                        for _ in range(45):
                            time.sleep(0.4)
                            cand = c.tool("runtime_inspect", {"session_id": s12, "aspect": "trace_target"})
                            if (cand.get("rehooks", 0) >= 1 and cand.get("matches") is True
                                    and cand.get("hookInstalled") is True
                                    and cand.get("hookTarget") != first_target):
                                promoted = cand
                                break
                        check("trace hook re-arms on tier promotion",
                              promoted is not None
                              and promoted.get("hookTarget") != first_target,
                              repr((first_target, promoted)))
                        if promoted:
                            c.tool("runtime_inspect", {"session_id": s12, "aspect": "trace_clear"})
                            time.sleep(0.6)
                            trp = c.tool("runtime_inspect", {"session_id": s12, "aspect": "trace"})
                            check("trace keeps recording after re-hook",
                                  trp.get("hookInstalled") is True and trp.get("count", 0) > 0,
                                  repr((trp.get("hookInstalled"), trp.get("count"))))
                        c.tool("debug_terminate", {"session_id": s12})
                finally:
                    c.tool("oracle_config", {"action": "set", "oracle": "keysharp", "path": ks_exe})
            else:
                print("SKIP  trace tier promotion rehook (no Release Keysharp build beside the Debug oracle)")

            # 4l. Hook virtualisation & hotkey control (inline user32 trampolines in
            #     key_tracker + UI-thread marshaler via Bridge.cs run_native).
            l13 = c.tool("debug_launch", {"source": KS_HOOKS, "interpreter": "keysharp",
                                          "stop_on_entry": False, "headless": True,
                                          "block_hooks": True})
            s13 = l13.get("sessionId")
            check("hook-virtualisation session running",
                  l13.get("ok") is True and l13.get("state") == "running", repr(l13))
            if s13:
                rt13 = {}
                for _ in range(40):
                    time.sleep(0.3)
                    rt13 = c.tool("runtime_inspect", {"session_id": s13})
                    if rt13.get("bridgeReady"):
                        break
                hks = {}
                hooks_res = {}
                for _ in range(25):
                    hks = c.tool("key_history", {"session_id": s13, "action": "hotkeys"})
                    hooks_res = c.tool("key_history", {"session_id": s13, "action": "hooks"})
                    if hks.get("hotkeys") and hooks_res.get("hooks"):
                        break
                    time.sleep(0.2)
                hk_list = hks.get("hotkeys", [])
                hook_list = hooks_res.get("hooks", [])
                check("Keysharp RegisterHotKey virtualized under block_hooks=True",
                      hks.get("ok") is True and hks.get("blockHooks") is True
                      and hks.get("hooksEnabled") is False
                      and any("K" in str(h.get("combo", "")) and h.get("blocked") is True
                              and h.get("active") is True for h in hk_list),
                      repr(hks))
                check("Keysharp WH_KEYBOARD_LL virtualized under block_hooks=True",
                      hooks_res.get("ok") is True and hooks_res.get("blockHooks") is True
                      and any(h.get("hookType") == "WH_KEYBOARD_LL" and h.get("virtualized") is True
                              and h.get("blocked") is True for h in hook_list),
                      repr(hooks_res))
                # Negative control: counters start at 0 before dispatch.
                hk0 = c.tool("eval", {"session_id": s13, "expr": "g_hk_hits"})
                ll0 = c.tool("eval", {"session_id": s13, "expr": "g_ll_hits"})
                check("hotkey hit counters start at 0",
                      hk0.get("ok") is True and str(hk0.get("result")) == "0"
                      and ll0.get("ok") is True and str(ll0.get("result")) == "0",
                      repr((hk0, ll0)))
                d_hk = c.tool("key_history", {"session_id": s13, "action": "dispatch", "key": "^+k"})
                time.sleep(0.3)
                hk1 = c.tool("eval", {"session_id": s13, "expr": "g_hk_hits"})
                check("dispatch WM_HOTKEY invokes virtualized Keysharp hotkey",
                      d_hk.get("ok") is True and d_hk.get("method") == "wm_hotkey"
                      and hk1.get("ok") is True and str(hk1.get("result")) == "1",
                      repr((d_hk, hk1)))
                d_ll = c.tool("key_history", {"session_id": s13, "action": "dispatch",
                                              "key": "^+j", "source": "ll_hook"})
                time.sleep(0.3)
                ll1 = c.tool("eval", {"session_id": s13, "expr": "g_ll_hits"})
                check("dispatch KBDLLHOOKSTRUCT invokes virtualized Keysharp hook hotkey",
                      d_ll.get("ok") is True and d_ll.get("method") == "wh_keyboard_ll"
                      and ll1.get("ok") is True and str(ll1.get("result")) == "1",
                      repr((d_ll, ll1)))
                t_on = c.tool("key_history", {"session_id": s13, "action": "toggle_hooks", "enabled": True})
                hooks_live = c.tool("key_history", {"session_id": s13, "action": "hooks"}).get("hooks", [])
                check("toggle_hooks enabled=True activates OS Keysharp hooks",
                      t_on.get("ok") is True and t_on.get("blockHooks") is False
                      and t_on.get("hooksEnabled") is True
                      and any(h.get("hookType") == "WH_KEYBOARD_LL" and h.get("virtualized") is False
                              and h.get("osHandle") not in (None, "0x0") for h in hooks_live),
                      repr((t_on, hooks_live)))
                rec = c.tool("key_history", {"session_id": s13, "action": "reclaim_hooks"})
                check("reclaim_hooks succeeds on Keysharp",
                      rec.get("ok") is True and rec.get("hooksEnabled") is True, repr(rec))
                t_off = c.tool("key_history", {"session_id": s13, "action": "toggle_hooks", "enabled": False})
                hooks_virt = c.tool("key_history", {"session_id": s13, "action": "hooks"}).get("hooks", [])
                check("toggle_hooks enabled=False re-virtualizes Keysharp hooks",
                      t_off.get("ok") is True and t_off.get("blockHooks") is True
                      and t_off.get("hooksEnabled") is False
                      and any(h.get("hookType") == "WH_KEYBOARD_LL" and h.get("virtualized") is True
                              for h in hooks_virt),
                      repr((t_off, hooks_virt)))
                c.tool("debug_terminate", {"session_id": s13})

        # 5. Live attach: external Keysharp started with /Debug (instrumented),
        #    hub asks it to connect out via Keysharp.exe --attach.
        if ks_exe and os.path.exists(ks_exe):
            import tempfile
            tmp = tempfile.mkdtemp(prefix="ahk-keysharp-attach-")
            script = os.path.join(tmp, "loop.ahk")
            with open(script, "w", encoding="utf-8") as f:
                f.write(KS_LOOP)
            attach_proc = subprocess.Popen(
                [ks_exe, "/Debug=127.0.0.1:9", "/ErrorStdOut", script],
                stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)
            time.sleep(6)  # Roslyn compile + failed debugger connect, then idle loop
            att = c.tool("debug_attach", {"pid": attach_proc.pid, "pause_on_attach": True,
                                          "suppress_dialogs": True})
            asid = att.get("sessionId")
            check("debug_attach Keysharp paused", att.get("ok") is True and att.get("state") == "paused",
                  repr(att))
            if asid:
                rt = {}
                for _ in range(30):
                    time.sleep(0.3)
                    rt = c.tool("runtime_inspect", {"session_id": asid})
                    if rt.get("bridgeReady"):
                        break
                check("bridge ready after attach", rt.get("bridgeReady") is True, repr(rt))
                det = c.tool("debug_detach", {"session_id": asid})
                check("debug_detach Keysharp", det.get("ok") is True, repr(det))
                # Re-attach into the same live process: the hub re-loads the agent
                # and the bridge must re-arm (g_stopping cleared, cached hostfxr entry).
                time.sleep(0.8)
                att2 = c.tool("debug_attach", {"pid": attach_proc.pid, "pause_on_attach": True,
                                               "suppress_dialogs": True})
                asid2 = att2.get("sessionId")
                check("debug_attach again into already-attached process",
                      att2.get("ok") is True and att2.get("state") == "paused", repr(att2))
                if asid2:
                    rt2 = {}
                    for _ in range(40):
                        time.sleep(0.3)
                        rt2 = c.tool("runtime_inspect", {"session_id": asid2})
                        if rt2.get("bridgeReady"):
                            break
                    check("bridge re-armed after re-attach", rt2.get("bridgeReady") is True, repr(rt2))
                    eva = c.tool("eval", {"session_id": asid2, "expr": "2 + 3"})
                    check("eval works after re-attach",
                          eva.get("ok") is True and str(eva.get("result")) == "5", repr(eva))
                    tt2 = c.tool("runtime_inspect", {"session_id": asid2, "aspect": "trace_target"})
                    check("trace hook re-armed after re-attach",
                          tt2.get("hookInstalled") is True and tt2.get("matches") is True, repr(tt2))
                    det2 = c.tool("debug_detach", {"session_id": asid2})
                    check("debug_detach after re-attach", det2.get("ok") is True, repr(det2))
    finally:
        if attach_proc is not None:
            try:
                attach_proc.terminate()
                attach_proc.wait(timeout=5)
            except Exception:
                pass
        c.close()

    print(f"\nKeysharp module: {'PASS' if failures == 0 else 'FAIL'} ({failures} failures)")
    return 1 if failures else 0


if __name__ == "__main__":
    sys.exit(main())
