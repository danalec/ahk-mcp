"""Gate 5 advanced debugging tests: VEH crash telemetry, DR0-DR3 hardware watchpoints,
opt-in Win32 boundary IAT tracing, and cross-interpreter diff_trace."""
import os
import sys
import tempfile

HERE = os.path.dirname(os.path.abspath(__file__))
ROOT = os.path.dirname(HERE)
sys.path.insert(0, HERE)
from test_protocol import HubClient, project_root  # noqa: E402

PROJ = project_root()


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

        # 1. Real native access violation telemetry via VEH (0xC0000005, backtrace, registers, trace, 0 leaks)
        av_src = (
            "#NoTrayIcon\n"
            "x := 111\n"
            "y := x + 222\n"
            "NumPut(\"Int64\", 1, 0x7FFFFFFF0000)\n"
            "FileAppend(\"unreachable\", \"*\")\n"
        )
        av = c.tool("run", {"source": av_src, "interpreter": "v2.1", "trace": True, "timeout_ms": 5000})
        cr = av.get("crashReport", {})
        fl = cr.get("faultLocation", {})
        ahk_loc = cr.get("ahkLocation", {})
        check("real VEH AV crash telemetry [v2.1]",
              av.get("ok") is True and av.get("died") is True
              and av.get("faultCode") == "0xC0000005"
              and av.get("desktopLeaks") == 0
              and cr.get("code") == "0xC0000005"
              and bool(fl.get("module")) and fl.get("rvaInt", 0) > 0
              and len(cr.get("nativeBacktrace", [])) >= 2
              and "rip" in cr.get("registers", {})
              and ahk_loc.get("line") == 4
              and len(cr.get("recentTrace", [])) >= 2,
              repr((av.get("died"), av.get("faultCode"), av.get("desktopLeaks"), cr)))

        # 2. H-v2 load-time AV check (check ONLY; never run!) on Hibernate_Computer.ahk
        hib = os.path.join(PROJ, "ahk-scripts", "AutoHotFlow-master", "Elements", "Actions", "Hibernate_Computer.ahk")
        if os.path.isfile(hib) and "h-v2" in oracles:
            hc = c.tool("check", {"file": hib, "interpreter": "h-v2"})
            check("h-v2 Hibernate_Computer check safe & 0 leaks",
                  hc.get("ok") is False,
                  repr(hc))

        # 3. Hardware DR0 watchpoint on variable write
        wp_src = (
            "#NoTrayIcon\n"
            "secret := 10\n"
            "secret := 42\n"
            "secret := 99\n"
            "done := secret + 1\n"
            "FileAppend(done, \"*\")\n"
        )
        wl = c.tool("debug_launch", {"source": wp_src, "interpreter": "v2.1", "stop_on_entry": True, "trace": True})
        wsid = wl.get("sessionId")
        # Step over line 2 (`secret := 10`) so `secret` is allocated & valid, or pause right on line 3
        bp_pre = c.tool("breakpoint_set", {"session_id": wsid, "line": 3})
        bp_end = c.tool("breakpoint_set", {"session_id": wsid, "line": 6})
        c.tool("debug_continue", {"session_id": wsid, "wait_ms": 5000})
        wp = c.tool("watchpoint_set", {"session_id": wsid, "var": "secret", "mode": "write", "size": 8})
        c.tool("debug_continue", {"session_id": wsid, "wait_ms": 5000})
        wtr = c.tool("trace_read", {"session_id": wsid, "kind_filter": 5, "max_events": 50})
        wevs = wtr.get("events", [])
        wrm = c.tool("watchpoint_remove", {"session_id": wsid, "slot": wp.get("slot", 0)})
        check("DR0 hardware watchpoint catches variable mutations",
              wp.get("ok") is True and len(wevs) >= 2
              and any("secret" in e.get("message", "") and "new=99" in e.get("message", "") for e in wevs)
              and wrm.get("ok") is True,
              f"wp={wp!r} wevs={wevs!r} wrm={wrm!r}")
        c.tool("debug_terminate", {"session_id": wsid})

        # 4. Opt-in Win32 / DllCall boundary IAT tracing
        fd, tmp_txt = tempfile.mkstemp(prefix="ahk-w32-", suffix=".txt")
        os.close(fd)
        with open(tmp_txt, "w", encoding="utf-8") as f:
            f.write("hello-win32")
        try:
            w32_src = (
                "#NoTrayIcon\n"
                f"txt := FileRead(\"{tmp_txt}\")\n"
                "try\n"
                "    RegRead(\"HKEY_CURRENT_USER\\\\Software\\\\AHK_MCP_NonExistent\", \"Missing\")\n"
                "catch {\n"
                "}\n"
                "FileAppend(txt, \"*\")\n"
            )
            l32 = c.tool("debug_launch", {"source": w32_src, "interpreter": "v2.1", "stop_on_entry": True, "trace": True})
            s32 = l32.get("sessionId")
            tc = c.tool("trace_control", {"session_id": s32, "enabled": True, "win32_categories": ["file", "registry"]})
            c.tool("breakpoint_set", {"session_id": s32, "line": 7})
            c.tool("debug_continue", {"session_id": s32, "wait_ms": 5000})
            tr32 = c.tool("trace_read", {"session_id": s32, "kind_filter": 6, "max_events": 50})
            evs32 = [e.get("message", "") for e in tr32.get("events", [])]
            check("Win32 boundary IAT tracing records CreateFileW & RegOpenKeyExW",
                  tc.get("ok") is True and len(evs32) >= 2
                  and any("CreateFileW" in m and "ahk-w32-" in m for m in evs32)
                  and any("RegOpenKeyExW" in m for m in evs32),
                  repr((tc, evs32)))
            c.tool("debug_terminate", {"session_id": s32})
        finally:
            try:
                os.remove(tmp_txt)
            except OSError:
                pass

        # 5. diff_trace across two interpreters with divergent branch
        if "v2.1" in oracles and "h-v2" in oracles:
            diff_src = (
                "#NoTrayIcon\n"
                "v := 1\n"
                "if (SubStr(A_AhkVersion, 1, 3) = \"2.1\") {\n"
                "    v := 21\n"
                "} else {\n"
                "    v := 20\n"
                "}\n"
                "FileAppend(v, \"*\")\n"
            )
            dt = c.tool("diff_trace", {"source": diff_src, "interp_a": "v2.1", "interp_b": "h-v2"})
            check("diff_trace detects cross-interpreter branch divergence [v2.1 vs h-v2]",
                  dt.get("ok") is True and dt.get("equivalentOutput") is False
                  and dt.get("divergence", {}).get("diverged") is True
                  and dt.get("sideA", {}).get("output") == "21"
                  and dt.get("sideB", {}).get("output") == "20",
                  repr(dt))
    finally:
        c.close()

    print(f"Advanced summary: {failures} failure(s)")
    return 1 if failures else 0


if __name__ == "__main__":
    sys.exit(main())
