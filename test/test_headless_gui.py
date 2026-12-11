"""Gate 14 tests: Memory-only GUI & zero-popup debugging with on-demand gui_render."""
import os
import sys
import time

HERE = os.path.dirname(os.path.abspath(__file__))
ROOT = os.path.dirname(HERE)
PROJ = os.path.dirname(ROOT)
sys.path.insert(0, HERE)
from test_protocol import HubClient  # noqa: E402


def find_rust_ahk():
    p = os.path.join(PROJ, "ahk", "target", "release", "ahk.exe")
    return p if os.path.isfile(p) else ""


def main():
    failures = 0

    def check(name, cond, detail=""):
        nonlocal failures
        if cond:
            print(f"PASS  {name}")
        else:
            failures += 1
            print(f"FAIL  {name}: {detail}")

    rust_exe = find_rust_ahk()
    cli = ["--rust-ahk", rust_exe] if rust_exe else []
    c = HubClient(cli)
    try:
        # 1. Vanilla debug_launch(headless=False, suppress_dialogs=True, render_gui=False)
        #    Must suppress MsgBox in memory and create the Gui + child controls without rendering.
        van_src = (
            'g := Gui(, "MemOnlyWindow")\n'
            'g.Add("Edit", "w200", "secret-edit-val")\n'
            'g.Add("Button", "w80", "ApplyNow")\n'
            'g.Show("w260 h140")\n'
            'MsgBox("should-not-popup")\n'
            'Sleep(50)\n'
            'x := 1\n'
        )
        dl = c.tool("debug_launch", {
            "source": van_src,
            "interpreter": "v2.1",
            "stop_on_entry": True,
            "headless": False,
            "suppress_dialogs": True,
            "render_gui": False,
        })
        sid = dl.get("sessionId", "")
        check("vanilla debug_launch(headless=False, render_gui=False) returns session",
              dl.get("ok") is True and bool(sid)
              and dl.get("suppressDialogs") is True and dl.get("renderGui") is False,
              repr(dl))

        # Step past MsgBox & Sleep -> hit breakpoint on x := 1
        c.tool("breakpoint_set", {"session_id": sid, "line": 7})
        cont = c.tool("debug_continue", {"session_id": sid, "wait_ms": 5000})
        check("continued past MsgBox and Gui.Show without hanging",
              cont.get("ok") is True and cont.get("state") == "paused",
              repr(cont))

        # gui_render list: GUI window exists with visible=False & suppressedShow=True
        gl = c.tool("gui_render", {"session_id": sid, "action": "list"})
        wins = [w for w in gl.get("windows", []) if w.get("title") == "MemOnlyWindow"]
        check("gui_render list sees hidden MemOnlyWindow with suppressedShow=true and MsgBox captured",
              gl.get("ok") is True and gl.get("renderGui") is False
              and len(wins) >= 1 and wins[0].get("visible") is False
              and wins[0].get("suppressedShow") is True
              and any("should-not-popup" in d.get("raw", "") for d in gl.get("dialogs", [])),
              repr(gl))

        target_hwnd = wins[0].get("hwnd", "") if wins else ""

        # gui_render inspect: read child controls from memory while window is still hidden
        gi = c.tool("gui_render", {"session_id": sid, "action": "inspect", "hwnd": target_hwnd})
        iwins = gi.get("windows", [])
        ctrls = iwins[0].get("controls", []) if iwins else []
        ctrl_texts = {ct.get("text", "") for ct in ctrls}
        ctrl_classes = {ct.get("class", "").lower() for ct in ctrls}
        check("gui_render inspect reads Edit & Button controls in memory without rendering",
              gi.get("ok") is True and len(iwins) == 1 and iwins[0].get("visible") is False
              and "secret-edit-val" in ctrl_texts and "ApplyNow" in ctrl_texts
              and any("edit" in cls for cls in ctrl_classes),
              repr(gi))

        # Step once (or step_into) while pumping OR poll ShowWindowAsync:
        # Note: ShowWindowAsync posts show to the owner thread, which renders once pumped
        # or immediately updates window visibility. Let's request show -> check or pump!
        gs = c.tool("gui_render", {"session_id": sid, "action": "show", "hwnd": target_hwnd})
        visible_after_show = any(w.get("visible") is True for w in gs.get("windows", []))
        if not visible_after_show:
            # If the main thread was blocked in DBGp recv(), let's run 1 step/short timer pump
            for _ in range(10):
                time.sleep(0.05)
                chk_list = c.tool("gui_render", {"session_id": sid, "action": "list", "hwnd": target_hwnd})
                if any(w.get("visible") is True for w in chk_list.get("windows", [])):
                    visible_after_show = True
                    gs = chk_list
                    break
        if not visible_after_show:
            # Advance execution briefly so Win32 message queue processes async SW_SHOWNOACTIVATE
            c.tool("breakpoint_set", {"session_id": sid, "line": 6})
            c.tool("debug_step", {"session_id": sid, "mode": "over", "wait_ms": 1000})
            time.sleep(0.05)
            gs = c.tool("gui_render", {"session_id": sid, "action": "list", "hwnd": target_hwnd})
            visible_after_show = any(w.get("visible") is True for w in gs.get("windows", []))

        check("gui_render show makes target window visible on demand",
              gs.get("ok") is True and visible_after_show,
              repr(gs))

        # gui_render hide -> hides again
        gh = c.tool("gui_render", {"session_id": sid, "action": "hide", "hwnd": target_hwnd})
        hidden_after = any(w.get("visible") is False for w in gh.get("windows", []))
        if not hidden_after:
            c.tool("debug_step", {"session_id": sid, "mode": "over", "wait_ms": 1000})
            time.sleep(0.05)
            gh = c.tool("gui_render", {"session_id": sid, "action": "list", "hwnd": target_hwnd})
            hidden_after = any(w.get("visible") is False for w in gh.get("windows", []))
        check("gui_render hide conceals window again",
              gh.get("ok") is True and hidden_after,
              repr(gh))

        # gui_render configure -> updates renderGui + suppressDialogs live
        gc = c.tool("gui_render", {
            "session_id": sid,
            "action": "configure",
            "render_gui": True,
            "suppress_dialogs": True,
        })
        check("gui_render configure toggles renderGui flag cleanly",
              gc.get("ok") is True and gc.get("renderGui") is True and gc.get("suppressDialogs") is True,
              repr(gc))

        c.tool("debug_terminate", {"session_id": sid})

        # 2. Unhandled runtime throw in debug_launch -> popup suppressed & captured cleanly
        err_dl = c.tool("debug_launch", {
            "source": 'MsgBox("before-err")\nthrow Error("boom-debug")\n',
            "interpreter": "v2.1",
            "stop_on_entry": False,
            "headless": False,
            "suppress_dialogs": True,
            "render_gui": False,
        })
        esid = err_dl.get("sessionId", "")
        term_err = None
        for _ in range(30):
            slist = c.tool("debug_sessions").get("sessions", [])
            mine = [x for x in slist if x.get("sessionId") == esid]
            if mine and mine[0].get("state") in ("exited", "crashed"):
                break
            time.sleep(0.05)
        term_err = c.tool("debug_terminate", {"session_id": esid})
        dlgs_err = term_err.get("dialogs", [])
        check("unhandled throw + MsgBox suppressed cleanly without popup in non-headless debug",
              term_err.get("ok") is True
              and any("before-err" in d.get("raw", "") for d in dlgs_err)
              and any("boom-debug" in d.get("raw", "") for d in dlgs_err),
              repr(term_err))

        # 3. Rust ahk debug_launch(headless=False, suppress_dialogs=True, render_gui=False)
        if rust_exe:
            rdl = c.tool("debug_launch", {
                "source": 'g := Gui(, "RustHidden")\ne := g.Add("Edit", , "rust-mem")\ng.Show()\nMsgBox("rust-popup")\nFileAppend("done=" e.Value, "*")\nExitApp()\n',
                "interpreter": "rust-v2.1",
                "stop_on_entry": False,
                "headless": False,
                "suppress_dialogs": True,
                "render_gui": False,
            })
            rsid = rdl.get("sessionId", "")
            check("Rust debug_launch accepts suppress_dialogs + render_gui=False",
                  rdl.get("ok") is True and rdl.get("suppressDialogs") is True and rdl.get("renderGui") is False,
                  repr(rdl))
            rg_stat = c.tool("gui_render", {"session_id": rsid, "action": "list"})
            check("gui_render reports cleanly for Rust session",
                  rg_stat.get("ok") is True and rg_stat.get("renderGui") is False,
                  repr(rg_stat))
            for _ in range(30):
                slist = c.tool("debug_sessions").get("sessions", [])
                mine = [x for x in slist if x.get("sessionId") == rsid]
                if mine and mine[0].get("state") in ("exited", "crashed"):
                    break
                time.sleep(0.05)
            rterm = c.tool("debug_terminate", {"session_id": rsid})
            check("Rust debug session finishes without popup and captures output",
                  rterm.get("ok") is True and "done=rust-mem" in rterm.get("output", ""),
                  repr(rterm))

            # 3b. Live Rust ahk gui_render over DBGp (list / inspect / show / hide / configure)
            live_src = (
                'g := Gui(, "RustLiveGui")\n'
                'g.Add("Edit", "w180", "rust-box-text")\n'
                'g.Add("Button", "w80", "RustGo")\n'
                'g.Show("w260 h140")\n'
                'x := 1\n'
            )
            rdl2 = c.tool("debug_launch", {
                "source": live_src,
                "interpreter": "rust-v2",
                "stop_on_entry": True,
                "headless": True,
                "suppress_dialogs": True,
                "render_gui": False,
            })
            rsid2 = rdl2.get("sessionId", "")
            c.tool("breakpoint_set", {"session_id": rsid2, "line": 5})
            rcont = c.tool("debug_continue", {"session_id": rsid2, "wait_ms": 5000})
            rgl = c.tool("gui_render", {"session_id": rsid2, "action": "list"})
            rwins = [w for w in rgl.get("windows", []) if w.get("title") == "RustLiveGui"]
            rhwnd = rwins[0].get("hwnd", "") if rwins else ""
            check("Rust debug gui_render list reads hidden GUI in memory",
                  rcont.get("ok") is True and rcont.get("state") == "paused"
                  and rgl.get("ok") is True and len(rwins) == 1
                  and rwins[0].get("visible") is False
                  and rwins[0].get("shownInMemory") is True,
                  repr((rcont, rgl)))

            rgi = c.tool("gui_render", {"session_id": rsid2, "action": "inspect", "hwnd": rhwnd})
            r_iwins = rgi.get("windows", [])
            r_ctrls = r_iwins[0].get("controls", []) if r_iwins else []
            r_texts = {ct.get("text", "") for ct in r_ctrls}
            check("Rust debug gui_render inspect returns live child controls",
                  rgi.get("ok") is True and len(r_iwins) == 1
                  and "rust-box-text" in r_texts and "RustGo" in r_texts,
                  repr(rgi))

            rgs = c.tool("gui_render", {"session_id": rsid2, "action": "show", "hwnd": rhwnd})
            r_shown = any(w.get("hwnd") == rhwnd and w.get("visible") is True for w in rgs.get("windows", []))
            rgh = c.tool("gui_render", {"session_id": rsid2, "action": "hide", "hwnd": rhwnd})
            r_hidden = any(w.get("hwnd") == rhwnd and w.get("visible") is False for w in rgh.get("windows", []))
            rgc = c.tool("gui_render", {"session_id": rsid2, "action": "configure", "render_gui": True, "suppress_dialogs": False})
            check("Rust debug gui_render show/hide/configure toggle live state",
                  rgs.get("ok") is True and r_shown and rgs.get("toggledCount") == 1
                  and rgh.get("ok") is True and r_hidden
                  and rgc.get("ok") is True and rgc.get("renderGui") is True and rgc.get("suppressDialogs") is False,
                  repr((rgs, rgh, rgc)))

            c.tool("debug_terminate", {"session_id": rsid2})
        else:
            print("SKIP  Rust ahk binary not built for Gate 14 Rust check")

        # 3c. iat_shield prunes destroyed HWNDs from tracked windows
        prune_src = (
            'g1 := Gui(, "DestroyedWin")\n'
            'g1.Show("w180 h100")\n'
            'g1.Destroy()\n'
            'g2 := Gui(, "SurvivingWin")\n'
            'g2.Add("Text", , "alive")\n'
            'g2.Show("w180 h100")\n'
            'Sleep(50)\n'
        )
        pdl = c.tool("debug_launch", {
            "source": prune_src,
            "interpreter": "v2.1",
            "stop_on_entry": True,
            "headless": True,
            "suppress_dialogs": True,
            "render_gui": False,
        })
        psid = pdl.get("sessionId", "")
        c.tool("breakpoint_set", {"session_id": psid, "line": 7})
        pcont = c.tool("debug_continue", {"session_id": psid, "wait_ms": 5000})
        pgl = c.tool("gui_render", {"session_id": psid, "action": "list"})
        ptitles = {w.get("title", "") for w in pgl.get("windows", [])}
        check("iat_shield DestroyWindow pruning excludes DestroyedWin and keeps SurvivingWin",
              pcont.get("ok") is True and "SurvivingWin" in ptitles and "DestroyedWin" not in ptitles,
              repr((pcont, pgl)))
        c.tool("debug_terminate", {"session_id": psid})

    finally:
        c.close()

    # 4. Compact profile tool_search finds gui_render
    cc = HubClient(["--tool-profile", "compact"])
    try:
        sr = cc.tool("tool_search", {"query": "gui render popup msgbox show"})
        names = [m.get("name") for m in sr.get("matches", [])]
        check("compact profile tool_search finds gui_render",
              "gui_render" in names,
              repr(sr))
    finally:
        cc.close()

    print(f"Headless GUI summary: {failures} failure(s)")
    return 1 if failures else 0


if __name__ == "__main__":
    raise SystemExit(main())
