"""Gate 7 binary insights tests: Enter+Exit Win32/COM/DllCall tracing,
call-edge tracing & inclusive callHotspots, memory_read/modules_list,
direct Rust ahk MCP bridge, and batch probe_matrix."""
import os
import sys
import tempfile

HERE = os.path.dirname(os.path.abspath(__file__))
ROOT = os.path.dirname(HERE)
PROJ = os.path.dirname(ROOT)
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
    try:
        # 1. Tool registry count == 37
        tl = c.call("tools/list")
        tlist = tl.get("result", {}).get("tools", [])
        tnames = {t.get("name") for t in tlist}
        check("tools/list exposes 37 tools",
              len(tlist) == 37 and {"memory_read", "modules_list", "rust_ahk_surface", "probe_matrix"}.issubset(tnames),
              f"count={len(tlist)} names={sorted(tnames)}")

        # 2. One-shot Enter+Exit Win32/COM/DllCall tracing preserving A_LastError
        fd, tmp_txt = tempfile.mkstemp(prefix="ahk-ins-", suffix=".txt")
        os.close(fd)
        with open(tmp_txt, "w", encoding="utf-8") as f:
            f.write("hello-insight")
        try:
            w_src = (
                "#NoTrayIcon\n"
                f"txt := FileRead(\"{tmp_txt}\")\n"
                "ev := EnvGet(\"TEMP\")\n"
                "tk := DllCall(\"kernel32\\GetTickCount\", \"UInt\")\n"
                "d := ComObject(\"Scripting.Dictionary\")\n"
                "try\n"
                "    RegRead(\"HKEY_CURRENT_USER\\\\Software\\\\AHK_MCP_NonExistent\", \"Missing\")\n"
                "catch {\n"
                "}\n"
                "err := DllCall(\"kernel32\\SetLastError\", \"UInt\", 1234)\n"
                "le := A_LastError\n"
                "FileAppend(txt \"|\" le, \"*\")\n"
            )
            rr = c.tool("run", {
                "source": w_src,
                "interpreter": "v2.1",
                "trace": True,
                "win32_categories": ["file", "dll", "process", "registry", "com"],
            })
            w_evs = [e for e in rr.get("trace", {}).get("events", []) if e.get("kind") == "win32"]
            apis = {e.get("api") for e in w_evs}
            has_detail = all("ret" in e and "lastError" in e and "durationUs" in e for e in w_evs)
            check("one-shot Enter+Exit Win32/COM/DllCall tracing preserves A_LastError",
                  rr.get("ok") is True and rr.get("output") == "hello-insight|1234"
                  and has_detail and len(w_evs) >= 4
                  and {"CreateFileW", "GetEnvironmentVariableW", "GetProcAddress", "CLSIDFromProgID", "RegOpenKeyExW"}.issubset(apis),
                  repr((rr.get("output"), sorted(apis), w_evs[:5])))
        finally:
            try:
                os.remove(tmp_txt)
            except OSError:
                pass

        # 3. Call-edge tracing (call_enter / call_leave) + inclusive callHotspots profiler + memory_read/modules_list
        call_src = (
            "#NoTrayIcon\n"
            "res := Outer(5)\n"
            "done := res + 1\n"
            "FileAppend(done, \"*\")\n"
            "Outer(n) {\n"
            "    s := Inner(n)\n"
            "    return s + 1\n"
            "}\n"
            "Inner(k) {\n"
            "    tot := 0\n"
            "    Loop k\n"
            "        tot += A_Index\n"
            "    return tot\n"
            "}\n"
        )
        dl = c.tool("debug_launch", {"source": call_src, "interpreter": "v2.1", "stop_on_entry": True, "trace": True})
        sid = dl.get("sessionId")
        tc = c.tool("trace_control", {"session_id": sid, "enabled": True, "trace_calls": True})

        ml = c.tool("modules_list", {"session_id": sid})
        mods = ml.get("modules", [])
        lay = ml.get("discoveredLayout", {})
        mbase = lay.get("moduleBase", "")
        mr_asc = c.tool("memory_read", {"session_id": sid, "address": mbase, "size": 16, "format": "ascii"})
        mr_u64 = c.tool("memory_read", {"session_id": sid, "address": mbase, "size": 16, "format": "u64"})
        check("modules_list & memory_read inspect target PE & layout",
              ml.get("ok") is True and len(mods) >= 3 and "preExecLine" in lay
              and mr_asc.get("ok") is True and mr_asc.get("hex", "").startswith("4d5a")
              and mr_asc.get("ascii", "").startswith("MZ")
              and mr_u64.get("ok") is True and len(mr_u64.get("u64", [])) == 2,
              repr((lay, mr_asc, mr_u64)))

        c.tool("breakpoint_set", {"session_id": sid, "line": 4})
        for _ in range(4):
            cont = c.tool("debug_continue", {"session_id": sid, "wait_ms": 5000})
            if cont.get("state") != "paused" or cont.get("frame", {}).get("where") == "Auto-execute thread":
                break
        tr_enter = c.tool("trace_read", {"session_id": sid, "kind_filter": 7, "max_events": 50})
        tr_leave = c.tool("trace_read", {"session_id": sid, "kind_filter": 8, "max_events": 50})
        prof = c.tool("profile_get", {"session_id": sid})
        call_hs = prof.get("callHotspots", [])
        check("call-edge events (call_enter/call_leave) & inclusive callHotspots recorded",
              tc.get("ok") is True
              and len(tr_enter.get("events", [])) >= 2
              and len(tr_leave.get("events", [])) >= 2
              and len(call_hs) >= 2
              and all("calls" in h and "inclusiveUs" in h for h in call_hs),
              repr((len(tr_enter.get("events", [])), len(tr_leave.get("events", [])), call_hs)))
        c.tool("debug_terminate", {"session_id": sid})

        # 4. Direct Rust ahk MCP bridge + rust_ahk_surface + diff_trace + probe_matrix
        ver = c.tool("version")
        rust_info = ver.get("rustAhk", {})
        if rust_info.get("available"):
            surf = c.tool("rust_ahk_surface", {"dialect": "v2", "name": "StrLen"})
            rchk = c.tool("check", {"source": "x := 1 + 2\n", "interpreter": "rust-v2.1"})
            rrun = c.tool("run", {"source": "x := 6 * 7\nMsgBox x\n", "interpreter": "rust-v2.1"})
            dt = c.tool("diff_trace", {
                "source": "x := 6 * 7\nMsgBox x\n",
                "interp_a": "rust-v2.1",
                "interp_b": "v2.1",
            })
            check("Rust ahk MCP bridge check, run, surface & diff_trace work",
                  surf.get("ok") is True and surf.get("state") == "value"
                  and rchk.get("ok") is True
                  and rrun.get("ok") is True and "42" in rrun.get("output", "")
                  and dt.get("ok") is True,
                  repr((surf, rchk, rrun, dt)))

            pm = c.tool("probe_matrix", {
                "mode": "check",
                "interpreters": ["v1", "v2.1", "rust-v2.1"],
                "cases": [
                    {"name": "assign_v2", "source": "x := [1, 2, 3]\n"},
                    {"name": "v2_func_expr", "source": "MsgBox(StrLen(\"abc\"))\n"},
                ],
            })
            check("probe_matrix batches checks across vanilla and Rust ahk",
                  pm.get("ok") is True and pm.get("totalCases") == 2 and len(pm.get("results", [])) == 2,
                  repr(pm))
        else:
            pm = c.tool("probe_matrix", {
                "mode": "check",
                "interpreters": ["v1", "v2.1"],
                "cases": [
                    {"name": "v1_cmd", "source": "MsgBox, hi\n"},
                    {"name": "v2_arr", "source": "x := [1, 2]\n"},
                ],
            })
            check("probe_matrix batches checks across vanilla dialects",
                  pm.get("ok") is True and pm.get("totalCases") == 2 and pm.get("divergedCases", 0) >= 1,
                  repr(pm))
    finally:
        c.close()

    # 5. Offline graceful degradation for RustAhkClient when missing exe specified
    c_off = HubClient(["--rust-ahk", r"Z:\nonexistent\ahk.exe"])
    try:
        off_surf = c_off.tool("rust_ahk_surface", {"dialect": "v2", "name": "StrLen"})
        check("offline RustAhkClient degrades gracefully",
              off_surf.get("ok") is False and "error" in off_surf,
              repr(off_surf))
    finally:
        c_off.close()

    print(f"Insights summary: {failures} failure(s)")
    return 1 if failures else 0


if __name__ == "__main__":
    sys.exit(main())
