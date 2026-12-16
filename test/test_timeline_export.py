"""Gate 18: Session event bus, process picker, time-travel timeline & trace export tests."""
import json
import os
import sys
import tempfile
import time

HERE = os.path.dirname(os.path.abspath(__file__))
sys.path.insert(0, HERE)
from test_protocol import HubClient  # noqa: E402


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
    tmp_dir = tempfile.mkdtemp(prefix="ahk-tl-export-")
    try:
        # 1. Launch live script with hotkey + suppressed MsgBox + traced loop -> test debug_processes
        src = (
            "Persistent()\n"
            "InstallKeybdHook()\n"
            "MsgBox('Suppressed hello dialog', 'TLTest')\n"
            "total := 0\n"
            "Loop 12 {\n"
            "    total += A_Index\n"
            "    Sleep(5)\n"
            "}\n"
            "done := total\n"
            "FileAppend('sum=' done, '*')\n"
            "Loop {\n"
            "    Sleep(40)\n"
            "}\n"
        )
        dl = c.tool("debug_launch", {
            "source": src,
            "interpreter": "v2.1",
            "stop_on_entry": True,
            "headless": True,
            "suppress_dialogs": True,
            "render_gui": False,
            "block_hooks": True,
            "trace": True,
        })
        sid = dl.get("sessionId", "")
        pid = dl.get("pid", 0)
        check("debug_launch with trace + block_hooks succeeds",
              dl.get("ok") is True and bool(sid) and pid > 0,
              repr(dl))

        procs = c.tool("debug_processes", {})
        check("debug_processes lists live launched AHK process",
              procs.get("ok") is True and any(p.get("pid") == pid for p in procs.get("processes", [])),
              repr(procs))

        # Run up to line 9 (`done := total`) then dispatch key and read timeline
        c.tool("breakpoint_set", {"session_id": sid, "line": 9})
        cont = c.tool("debug_continue", {"session_id": sid, "wait_ms": 8000})
        check("hits breakpoint after loop & suppressed MsgBox",
              cont.get("ok") is True and cont.get("paused") is True,
              repr(cont))

        c.tool("key_history", {
            "session_id": sid,
            "action": "dispatch",
            "key": "a",
            "source": "ll_hook",
            "event": "press",
        })

        tl = c.tool("timeline_read", {
            "session_id": sid,
            "capture_snapshot": True,
            "include_sources": True,
            "max_events": 1000,
        })
        evs = tl.get("timeline", [])
        tracks = {e.get("track") for e in evs}
        check("timeline_read aggregates exec, key, dialog, snapshot & source lines",
              tl.get("ok") is True
              and len(evs) >= 5
              and "exec" in tracks
              and "key" in tracks
              and "dialog" in tracks
              and "snapshot" in tracks
              and bool(tl.get("sources"))
              and len(tl.get("snapshots", [])) >= 1,
              f"tracks={tracks} len={len(evs)} keys={list(tl.keys())}")

        tl_slice = c.tool("timeline_read", {
            "session_id": sid,
            "last_ms": 50,
            "include_sources": False,
        })
        check("timeline_read(last_ms=50) slices trailing window",
              tl_slice.get("ok") is True and isinstance(tl_slice.get("timeline"), list)
              and len(tl_slice.get("timeline", [])) <= len(evs),
              repr(tl_slice))

        html_path = os.path.join(tmp_dir, "trace.html")
        exp_html = c.tool("trace_export", {
            "session_id": sid,
            "format": "html",
            "output_path": html_path,
        })
        html_ok = False
        if os.path.isfile(html_path):
            with open(html_path, "r", encoding="utf-8") as fh:
                h = fh.read()
            html_ok = (
                "window.__AHK_TRACE__=" in h
                and "AHK-MCP TIME-TRAVEL VIEWER" in h
                and "Suppressed hello dialog" in h
                and "total += A_Index" in h
            )
        check("trace_export(format='html') writes self-contained interactive scrubber HTML",
              exp_html.get("ok") is True and exp_html.get("format") == "html"
              and os.path.isfile(html_path) and html_ok and exp_html.get("bytes", 0) > 4000,
              repr(exp_html))

        sp_path = os.path.join(tmp_dir, "trace.speedscope.json")
        exp_sp = c.tool("trace_export", {
            "session_id": sid,
            "format": "speedscope",
            "output_path": sp_path,
        })
        sp_ok = False
        if os.path.isfile(sp_path):
            with open(sp_path, "r", encoding="utf-8") as fh:
                sp = json.load(fh)
            profs = sp.get("profiles", [])
            pevs = profs[0].get("events", []) if profs else []
            opens = sum(1 for e in pevs if e.get("type") == "O")
            closes = sum(1 for e in pevs if e.get("type") == "C")
            sp_ok = (
                "speedscope.app/file-format-schema.json" in sp.get("$schema", "")
                and len(sp.get("shared", {}).get("frames", [])) >= 1
                and opens >= 1 and opens == closes
            )
        check("trace_export(format='speedscope') writes balanced evented Speedscope JSON",
              exp_sp.get("ok") is True and exp_sp.get("format") == "speedscope" and sp_ok,
              repr(exp_sp))

        c.tool("debug_terminate", {"session_id": sid})
    finally:
        c.close()
        for fn in os.listdir(tmp_dir):
            try:
                os.remove(os.path.join(tmp_dir, fn))
            except OSError:
                pass
        try:
            os.rmdir(tmp_dir)
        except OSError:
            pass

    print(f"Timeline/Export summary: {failures} failure(s)")
    sys.exit(1 if failures else 0)


if __name__ == "__main__":
    main()
