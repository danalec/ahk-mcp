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
        tl = c.call("tools/list")
        tlist = tl.get("result", {}).get("tools", [])
        tnames = {t.get("name") for t in tlist}
        check("tools/list exposes 73 tools",
              len(tlist) == 73 and {"oracle_config", "upstream_config", "upstream_call", "memory_read", "modules_list", "rust_ahk_surface", "probe_matrix", "tool_search", "tool_call", "artifact_query", "pipeline_run", "gui_render", "key_history", "debug_processes", "timeline_read", "trace_export", "debug_ui", "autoitx"}.issubset(tnames),
              f"count={len(tlist)} names={sorted(tnames)}")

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

            tr_rust_src = (
                "#NoTrayIcon\n"
                "res := OuterR(5)\n"
                "FileAppend(res, \"*\")\n"
                "OuterR(n) {\n"
                "    return InnerR(n) + 1\n"
                "}\n"
                "InnerR(k) {\n"
                "    tot := 0\n"
                "    Loop k\n"
                "        tot += A_Index\n"
                "    return tot\n"
                "}\n"
            )
            r_tr = c.tool("run", {"source": tr_rust_src, "interpreter": "rust-v2.1", "trace": True})
            r_evs = r_tr.get("trace", {}).get("events", [])
            r_kinds = {e.get("kind") for e in r_evs}
            r_pr = r_tr.get("profile", {})
            check("Rust run trace=True emits line/call_enter/call_leave & callHotspots",
                  r_tr.get("ok") is True and r_tr.get("console") == "16"
                  and {"line", "call_enter", "call_leave"}.issubset(r_kinds)
                  and len(r_pr.get("hotspots", [])) >= 4
                  and len(r_pr.get("callHotspots", [])) >= 2,
                  repr((r_kinds, r_pr)))

            dt_match = c.tool("diff_trace", {
                "source": "#NoTrayIcon\na := 2\nb := a + 3\nFileAppend(b, \"*\")\n",
                "interp_a": "rust-v2.1",
                "interp_b": "v2.1",
            })
            dt_div = c.tool("diff_trace", {
                "source": (
                    "#NoTrayIcon\n"
                    "if InStr(A_AhkVersion, \"2.1\")\n"
                    "    x := 100\n"
                    "else\n"
                    "    x := 200\n"
                    "FileAppend(x, \"*\")\n"
                ),
                "interp_a": "rust-v2.1",
                "interp_b": "v2.1",
            })
            div_info = dt_div.get("divergence", {})
            check("line-by-line diff_trace across rust-v2.1 vs v2.1 detects parity & branch divergence",
                  dt_match.get("ok") is True
                  and dt_match.get("sideA", {}).get("eventCount", 0) > 0
                  and dt_match.get("sideB", {}).get("eventCount", 0) > 0
                  and dt_div.get("ok") is True
                  and (div_info.get("traceDiverged") is True or div_info.get("diverged") is True),
                  repr((dt_match, dt_div)))

            dbg_src = (
                "#NoTrayIcon\n"
                "SumUp(n) {\n"
                "    acc := n * 2\n"
                "    return acc + 1\n"
                "}\n"
                "x := 5\n"
                "res := SumUp(x)\n"
                "FileAppend(res, \"*\")\n"
            )
            rdl = c.tool("debug_launch", {"source": dbg_src, "interpreter": "rust-v2.1", "stop_on_entry": True})
            rsid = rdl.get("sessionId")
            rbp = c.tool("breakpoint_set", {"session_id": rsid, "line": 3})
            rcont = c.tool("debug_continue", {"session_id": rsid, "wait_ms": 5000})
            rstk = c.tool("stack_get", {"session_id": rsid})
            rstep = c.tool("debug_step", {"session_id": rsid, "mode": "over", "wait_ms": 5000})
            rvars = c.tool("vars_get", {"session_id": rsid, "context": "all"})
            rvset = c.tool("var_set", {"session_id": rsid, "name": "acc", "context": "local", "type": "integer", "value": "99"})
            rcont2 = c.tool("debug_continue", {"session_id": rsid, "wait_ms": 5000})
            rterm = c.tool("debug_terminate", {"session_id": rsid})
            loc_names = {v.get("name"): v.get("value") for v in rvars.get("locals", [])}
            check("Rust ahk native DBGp debug_launch/bp/continue/stack/vars/var_set/step works",
                  rdl.get("ok") is True and rbp.get("ok") is True
                  and rcont.get("paused") is True and rcont.get("frame", {}).get("line") == 3
                  and len(rstk.get("frames", [])) >= 2
                  and rstep.get("paused") is True and rstep.get("frame", {}).get("line") == 4
                  and loc_names.get("n") == "5" and loc_names.get("acc") == "10"
                  and rvset.get("ok") is True
                  and rcont2.get("state") == "exited"
                  and rterm.get("output") == "100",
                  repr((rdl, rcont, rstk, rstep, rvars, rvset, rcont2, rterm)))

            rust_exe = rust_info.get("path", "")
            hub_exe = os.path.join(os.path.dirname(os.path.dirname(os.path.abspath(__file__))), "bin", "ahk-mcp.exe")
            if rust_exe and os.path.exists(rust_exe) and os.path.exists(hub_exe):
                import json as _json, subprocess as _sp
                peer_env = os.environ.copy()
                peer_env["AHK_REFERENCE_MCP"] = hub_exe
                proc = _sp.Popen([rust_exe, "--mcp"], stdin=_sp.PIPE, stdout=_sp.PIPE, stderr=_sp.PIPE, env=peer_env)
                try:
                    req_init = '{"jsonrpc":"2.0","id":1,"method":"initialize","params":{"protocolVersion":"2025-03-26"}}\n'
                    req_diff = _json.dumps({
                        "jsonrpc": "2.0",
                        "id": 2,
                        "method": "tools/call",
                        "params": {"name": "diff", "arguments": {"source": "MsgBox, from-peer\n", "dialect": "v1"}},
                    }) + "\n"
                    out_bytes, _ = proc.communicate((req_init + req_diff).encode("utf-8"), timeout=15)
                    lines_p = [l for l in out_bytes.decode("utf-8", "replace").splitlines() if l.strip()]
                    diff_pay = _json.loads(_json.loads(lines_p[-1])["result"]["content"][0]["text"])
                    check("AHK_REFERENCE_MCP delegates Rust diff through ahk-mcp.exe without MsgBox hang",
                          diff_pay.get("v1", {}).get("hung") is False
                          and diff_pay.get("v1", {}).get("code") == 0,
                          repr(diff_pay))
                finally:
                    if proc.poll() is None:
                        proc.kill()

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

            au3_chk = c.tool("check", {"source": "Local $x = 20 + 22\nConsoleWrite($x)\n", "interpreter": "rust-au3"})
            au3_run = c.tool("run", {"source": "Local $x = 20 + 22\nConsoleWrite($x)\n", "interpreter": "rust-au3"})
            au3_srf = c.tool("rust_ahk_surface", {"dialect": "au3"})
            big_run = c.tool("run", {
                "source": "#NoTrayIcon\ns := \"\"\nLoop 20000\n    s .= \"x\"\nFileAppend(s, \"*\")\n",
                "interpreter": "rust-v2.1",
            })
            big_console = str(big_run.get("console", ""))
            check("rust-au3 dialect bridge and >16 KiB no-double-spill work",
                  au3_chk.get("ok") is True
                  and au3_run.get("ok") is True
                  and au3_run.get("console") == "42"
                  and au3_srf.get("dialect") == "au3"
                  and big_run.get("ok") is True
                  and "spilled" not in big_run
                  and len(big_console) == 20000,
                  repr((au3_chk, au3_run, au3_srf.get("dialect"), sorted(big_run.keys()), len(big_console))))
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
