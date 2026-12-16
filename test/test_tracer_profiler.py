"""Gate 3 in-memory flight recorder, line profiler, conditional/hit/log breakpoints, and v1 preparse check tests."""
import os
import sys
import time

HERE = os.path.dirname(os.path.abspath(__file__))
sys.path.insert(0, HERE)
from test_protocol import HubClient  # noqa: E402

LOOP_100K_V2 = (
    "#NoTrayIcon\n"
    "total := 0\n"
    "Loop 100000 {\n"
    "    total += A_Index\n"
    "}\n"
    'FileAppend(total, "*")\n'
)

BP_RULES_V2 = (
    "#NoTrayIcon\n"
    "i := 0\n"
    "Loop 600 {\n"
    "    i := A_Index\n"
    "    x := i * 2\n"
    "}\n"
    'FileAppend("done", "*")\n'
)

DBG_TRACE_V1 = (
    "#NoTrayIcon\n"
    "i := 0\n"
    "Loop, 50 {\n"
    "    i := A_Index\n"
    "}\n"
    "FileAppend, % i, *\n"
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

        # 1. 100k-iteration loop traced via run(..., trace=True)
        t0 = time.time()
        r = c.tool("run", {"source": LOOP_100K_V2, "interpreter": "v2.1", "trace": True})
        dt = time.time() - t0
        prof = r.get("profile", {})
        tr = r.get("trace", {})
        total_execs = prof.get("totalLineExecutions", 0)
        hotspots = prof.get("hotspots", [])
        check("100k loop trace & profiler [v2.1]",
              r.get("ok") is True and r.get("output") == "5000050000"
              and total_execs >= 200000
              and tr.get("totalEvents", 0) >= 200000
              and len(hotspots) >= 2
              and hotspots[0].get("hits", 0) >= 100000
              and dt < 10.0,
              f"dt={dt:.2f}s execs={total_execs} totalEv={tr.get('totalEvents')} hs={hotspots[:2]!r}")

        # 2. Live trace_control, trace_read, profile_get across x64 & x86 oracles
        for name in ["v2.1", "v2.1-x86", "v1", "h-v1", "h-v2"]:
            if name not in oracles:
                continue
            src = DBG_TRACE_V1 if name in ("v1", "h-v1") else BP_RULES_V2
            l = c.tool("debug_launch", {"source": src, "interpreter": name, "stop_on_entry": True, "trace": True})
            sid = l.get("sessionId")
            caps = l.get("capabilities", {})
            ct = c.tool("debug_continue", {"session_id": sid, "wait_ms": 5000})
            tr_r = c.tool("trace_read", {"session_id": sid, "max_events": 100})
            pr_r = c.tool("profile_get", {"session_id": sid})
            check(f"live trace & profile [{name}]",
                  l.get("ok") is True and caps.get("memTrace") is True
                  and tr_r.get("ok") is True and tr_r.get("totalEvents", 0) >= 50
                  and pr_r.get("ok") is True and pr_r.get("totalLineExecutions", 0) >= 50,
                  f"caps={caps!r} tr={tr_r.get('totalEvents')} pr={pr_r.get('totalLineExecutions')}")
            c.tool("debug_terminate", {"session_id": sid})

        # 3. Hit-count breakpoint (== 500) + Logpoint + Conditional breakpoint (i == 42)
        l = c.tool("debug_launch", {"source": BP_RULES_V2, "interpreter": "v2.1", "stop_on_entry": True, "trace": True})
        sid = l.get("sessionId")

        # Line 4: i := A_Index -> logpoint (must NOT pause!)
        lp = c.tool("breakpoint_set", {"session_id": sid, "line": 4, "log_message": "tick={i}"})
        # Line 5: x := i * 2 -> conditional breakpoint (i == 42) AND hit-count tested separately
        cbp = c.tool("breakpoint_set", {"session_id": sid, "line": 5, "condition": "i == 42"})
        check("set logpoint & conditional bp", lp.get("ok") is True and cbp.get("ok") is True, repr((lp, cbp)))

        cont = c.tool("debug_continue", {"session_id": sid, "wait_ms": 5000})
        vg = c.tool("vars_get", {"session_id": sid, "context": "global", "name": "i"})
        iv = vg.get("variable", {}).get("value")
        tr_lp = c.tool("trace_read", {"session_id": sid, "kind_filter": 2, "max_events": 50})
        log_msgs = [e.get("message", "") for e in tr_lp.get("events", [])]
        check("conditional breakpoint stopped at i == 42",
              cont.get("paused") is True and cont.get("frame", {}).get("line") == 5 and iv == "42",
              f"cont={cont!r} iv={iv!r}")
        check("logpoints recorded without pausing",
              len(log_msgs) >= 40 and any("tick=41" in m for m in log_msgs),
              f"count={len(log_msgs)} tail={log_msgs[-5:]!r}")

        # Remove conditional bp, set hit_condition '==' 500 on line 5 (after clearing hit counter by new bp)
        c.tool("breakpoint_remove", {"session_id": sid, "id": cbp.get("id")})
        hbp = c.tool("breakpoint_set", {"session_id": sid, "line": 5, "hit_condition": "==", "hit_value": 500})
        cont_h = c.tool("debug_continue", {"session_id": sid, "wait_ms": 5000})
        vg2 = c.tool("vars_get", {"session_id": sid, "context": "global", "name": "i"})
        iv2 = vg2.get("variable", {}).get("value")
        # Since loop was at i=42 when we resumed from line 5, 500 more hits of line 5 puts i at 42 + 500 = 542!
        check("hit_count == 500 breakpoint triggered accurately",
              hbp.get("ok") is True and cont_h.get("paused") is True and iv2 == "542",
              f"cont_h={cont_h!r} iv2={iv2!r}")
        c.tool("debug_terminate", {"session_id": sid})

        # 4. Vanilla v1 full-preparse check (catches SetTimer to nonexistent label AND executes 0 side effects)
        v1_side = "#NoTrayIcon\nFileAppend, LEAK, *\n"
        c_ok = c.tool("check", {"source": v1_side, "interpreter": "v1"})
        check("v1 check valid script ok", c_ok.get("ok") is True, repr(c_ok))

        v1_preparse_err = "#NoTrayIcon\nSetTimer, MissingLabel, 100\nreturn\n"
        c_bad = c.tool("check", {"source": v1_preparse_err, "interpreter": "v1"})
        check("v1 check catches preparse SetTimer error",
              c_bad.get("ok") is False and ("Target label" in c_bad.get("error", "") or "does not exist" in c_bad.get("error", "")),
              repr(c_bad))
    finally:
        c.close()

    print(f"Tracer/Profiler summary: {failures} failure(s)")
    return 1 if failures else 0


if __name__ == "__main__":
    sys.exit(main())
