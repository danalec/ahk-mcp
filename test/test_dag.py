"""Gate 12 tests: Declarative DAG Executor (pipeline_run), static cycle/ref validation,
typed object interpolation, conditionals/on_error, parallel speedup, same-session_id
serialization, output projection (return_nodes + select), and config presets."""
import http.server
import json
import os
import shutil
import sys
import tempfile
import threading
import time

HERE = os.path.dirname(os.path.abspath(__file__))
MOCK = os.path.join(HERE, "mock_mcp_server.py")
sys.path.insert(0, HERE)
from test_ghydra import MockGhydraState, make_handler  # noqa: E402
from test_upstream import AggClient  # noqa: E402


def main():
    failures = 0

    def check(name, cond, detail=""):
        nonlocal failures
        if cond:
            print(f"PASS  {name}")
        else:
            failures += 1
            print(f"FAIL  {name}: {detail}")

    tmp = tempfile.mkdtemp(prefix="ahk-dag-")
    stdio_spec = {"command": sys.executable, "args": ["-I", "-u", MOCK, "--mode", "stdio"], "timeoutMs": 20000}

    # Start mock GhydraMCP HTTP server for 1-turn crash -> ghydra_sync_crash test
    g_state = MockGhydraState()

    class _DagHttp(http.server.ThreadingHTTPServer):
        daemon_threads = True
        request_queue_size = 32

    g_srv = _DagHttp(("127.0.0.1", 0), make_handler(g_state))
    g_port = g_srv.server_address[1]
    threading.Thread(target=g_srv.serve_forever, daemon=True).start()

    cfg_path = os.path.join(tmp, "dag.json")
    with open(cfg_path, "w", encoding="utf-8") as f:
        json.dump({
            "upstreams": {
                "m1": stdio_spec,
                "m2": stdio_spec,
                "m3": stdio_spec,
            },
            "pipelines": {
                "parity_check": {
                    "description": "Check syntax across two interpreters in parallel",
                    "nodes": [
                        {"id": "v2", "tool": "check", "args": {"source": "${vars.source}", "interpreter": "v2"}},
                        {"id": "v21", "tool": "check", "args": {"source": "${vars.source}", "interpreter": "v2.1"}},
                    ],
                    "return_nodes": ["v2", "v21"],
                    "select": {
                        "v2": ["ok", "error", "line"],
                        "v21": ["ok", "error", "line"],
                    },
                }
            },
        }, f, indent=2)

    try:
        c = AggClient(["--config", cfg_path, "--ghydra-url", f"http://127.0.0.1:{g_port}"])
        try:
            # 1. Pre-flight static validation rejects cycles, unknown steps, invalid when, >32 nodes, recursive pipeline_run with ZERO side effects
            side_file = os.path.join(tmp, "should_not_exist.txt")
            cyc = c.tool("pipeline_run", {
                "nodes": [
                    {"id": "side", "tool": "run", "args": {"source": f'#NoTrayIcon\nFileAppend("LEAK", "{side_file}")\n', "interpreter": "v2.1"}},
                    {"id": "a", "tool": "version", "depends_on": ["b"]},
                    {"id": "b", "tool": "version", "depends_on": ["a"]},
                ]
            })
            unk = c.tool("pipeline_run", {
                "nodes": [
                    {"id": "a", "tool": "m1__echo", "args": {"text": "${steps.missing.text}"}},
                ]
            })
            bad_when = c.tool("pipeline_run", {
                "nodes": [
                    {"id": "a", "tool": "version", "when": "${steps.a.ok} && true"},
                ]
            })
            rec = c.tool("pipeline_run", {
                "nodes": [
                    {"id": "a", "tool": "pipeline_run", "args": {}},
                ]
            })
            too_many = c.tool("pipeline_run", {
                "nodes": [{"id": f"n{i}", "tool": "version"} for i in range(33)],
            })
            check("pre-flight static validation rejects cycle, unknown ref, bad when, recursion, >32 nodes with 0 side effects",
                  cyc.get("ok") is False and "cycle" in cyc.get("error", "").lower()
                  and not os.path.exists(side_file)
                  and unk.get("ok") is False and "missing" in unk.get("error", "")
                  and bad_when.get("ok") is False
                  and rec.get("ok") is False
                  and too_many.get("ok") is False,
                  repr((cyc, unk, bad_when, rec, too_many)))

            # 2. Typed integer/string interpolation + conditional when skipping + on_error continue
            p_typed = c.tool("pipeline_run", {
                "nodes": [
                    {"id": "s1", "tool": "m1__add", "args": {"a": 12, "b": 30}},
                    {"id": "s2", "tool": "m1__add", "args": {"a": "${steps.s1.structuredContent.sum}", "b": 8}},
                    {"id": "msg", "tool": "m1__echo", "args": {"text": "sum=${steps.s2.structuredContent.sum}"}},
                    {"id": "skip_me", "tool": "m1__echo", "args": {"text": "never"}, "when": "${steps.s1.structuredContent.sum} == 999"},
                    {"id": "run_me", "tool": "m1__echo", "args": {"text": "ran"}, "when": "exists(${steps.s1.structuredContent.sum})"},
                    {"id": "soft_fail", "tool": "m1__fail", "on_error": "continue"},
                ],
                "return_nodes": ["msg", "skip_me", "run_me", "soft_fail"],
            })
            check("typed int/string interpolation, when skipping, and on_error='continue'",
                  p_typed.get("ok") is True
                  and p_typed.get("statuses", {}).get("skip_me") == "skipped"
                  and p_typed.get("statuses", {}).get("run_me") == "ok"
                  and p_typed.get("statuses", {}).get("soft_fail") == "error"
                  and p_typed.get("steps", {}).get("msg", {}).get("text") == "echo:sum=50"
                  and p_typed.get("steps", {}).get("run_me", {}).get("text") == "echo:ran",
                  repr(p_typed))

            # on_error='fail' aborts downstream nodes
            p_abort = c.tool("pipeline_run", {
                "nodes": [
                    {"id": "boom", "tool": "m1__fail", "on_error": "fail"},
                    {"id": "after", "tool": "m1__echo", "args": {"text": "blocked"}, "depends_on": ["boom"]},
                ],
                "return_nodes": ["boom", "after"],
            })
            check("on_error='fail' aborts pipeline and skips downstream",
                  p_abort.get("ok") is False
                  and p_abort.get("statuses", {}).get("boom") == "error"
                  and p_abort.get("statuses", {}).get("after") == "skipped",
                  repr(p_abort))

            # 3. Typed Object handoff: 1-turn real AV crash -> ghydra_sync_crash + select projection
            p_crash = c.tool("pipeline_run", {
                "nodes": [
                    {
                        "id": "crash",
                        "tool": "run",
                        "args": {
                            "source": '#NoTrayIcon\nNumPut("Int64", 1, 0x7FFFFFFF0000)\n',
                            "interpreter": "v2.1",
                            "trace": True,
                            "timeout_ms": 5000,
                        },
                    },
                    {
                        "id": "sync",
                        "tool": "ghydra_sync_crash",
                        "args": {"crash_report": "${steps.crash.crashReport}"},
                        "when": "${steps.crash.died} == true",
                    },
                ],
                "return_nodes": ["crash", "sync"],
                "select": {
                    "crash": ["ok", "died", "faultCode", "crashReport.faultLocation"],
                    "sync": ["ok", "annotations"],
                },
                "save_artifacts": True,
            })
            c_step = p_crash.get("steps", {}).get("crash", {})
            s_step = p_crash.get("steps", {}).get("sync", {})
            check("1-turn crash -> typed object crashReport -> ghydra_sync_crash + select projection + save_artifacts",
                  p_crash.get("ok") is True
                  and c_step.get("died") is True
                  and c_step.get("faultCode") == "0xC0000005"
                  and "faultLocation" in c_step.get("crashReport", {})
                  and "trace" not in c_step
                  and s_step.get("ok") is True
                  and len(s_step.get("annotations", [])) >= 1
                  and len(g_state.comments) >= 1
                  and p_crash.get("artifactIds", {}).get("crash", "").startswith("art-"),
                  repr((p_crash, len(g_state.comments))))

            # 4. True parallel speedup across 3 independent upstreams (3 x 400ms < 950ms)
            t0 = time.time()
            p_par = c.tool("pipeline_run", {
                "max_concurrency": 4,
                "nodes": [
                    {"id": "w1", "tool": "m1__slow", "args": {"ms": 400}},
                    {"id": "w2", "tool": "m2__slow", "args": {"ms": 400}},
                    {"id": "w3", "tool": "m3__slow", "args": {"ms": 400}},
                ],
            })
            dt = time.time() - t0
            check("parallel DAG executes 3 independent 400ms nodes concurrently (< 950ms)",
                  p_par.get("ok") is True
                  and all(p_par.get("statuses", {}).get(k) == "ok" for k in ("w1", "w2", "w3"))
                  and dt < 0.95,
                  f"dt={dt:.3f}s resp={p_par!r}")

            # 5. Same-session_id serialization (concurrent-ready DBGp nodes serialized cleanly)
            dbg_src = (
                "#NoTrayIcon\n"
                "x := 41\n"
                "y := x + 1\n"
                "FileAppend(y, \"*\")\n"
            )
            p_dbg = c.tool("pipeline_run", {
                "max_concurrency": 4,
                "nodes": [
                    {"id": "launch", "tool": "debug_launch", "args": {"source": dbg_src, "interpreter": "v2.1", "stop_on_entry": True}},
                    {"id": "bp", "tool": "breakpoint_set", "args": {"session_id": "${steps.launch.sessionId}", "line": 3}},
                    {"id": "st1", "tool": "stack_get", "args": {"session_id": "${steps.launch.sessionId}"}},
                    {"id": "st2", "tool": "stack_get", "args": {"session_id": "${steps.launch.sessionId}"}},
                    {"id": "cont", "tool": "debug_continue", "args": {"session_id": "${steps.launch.sessionId}", "wait_ms": 5000}, "depends_on": ["bp", "st1", "st2"]},
                    {"id": "vg", "tool": "vars_get", "args": {"session_id": "${steps.launch.sessionId}", "context": "global", "name": "x"}, "depends_on": ["cont"]},
                    {"id": "term", "tool": "debug_terminate", "args": {"session_id": "${steps.launch.sessionId}"}, "depends_on": ["vg"]},
                ],
                "return_nodes": ["vg", "term"],
            })
            check("same-session_id DBGp nodes serialize cleanly without race errors",
                  p_dbg.get("ok") is True
                  and p_dbg.get("steps", {}).get("vg", {}).get("variable", {}).get("value") == "41"
                  and p_dbg.get("steps", {}).get("term", {}).get("ok") is True,
                  repr(p_dbg))

            # 6. Preset listing and execution (${vars.source})
            lp = c.tool("pipeline_run", {"list_presets": True})
            pr = c.tool("pipeline_run", {
                "preset": "parity_check",
                "vars": {"source": '#NoTrayIcon\nx := 1 + 2\n'},
            })
            check("config preset listing and parity_check execution with ${vars.source}",
                  lp.get("ok") is True and lp.get("count", 0) >= 1
                  and pr.get("ok") is True and pr.get("preset") == "parity_check"
                  and pr.get("steps", {}).get("v2", {}).get("ok") is True
                  and pr.get("steps", {}).get("v21", {}).get("ok") is True,
                  repr((lp, pr)))

            # 7. Template string starting with ${vars.*} and ending with '}' + pipeline timeout -> ok: False
            tpl_res = c.tool("pipeline_run", {
                "vars": {"hdr": "; hdr"},
                "nodes": [
                    {
                        "id": "fn",
                        "tool": "run",
                        "args": {
                            "source": "${vars.hdr}\nFn() {\n  FileAppend('tpl-ok', '*')\n  return 1\n}\nFn()\n",
                            "interpreter": "v2.1",
                        },
                    }
                ],
                "return_nodes": ["fn"],
            })
            to_res = c.tool("pipeline_run", {
                "timeout_ms": 80,
                "nodes": [
                    {"id": "s1", "tool": "m1__slow", "args": {"ms": 300}},
                    {"id": "s2", "depends_on": ["s1"], "tool": "m1__echo", "args": {"text": "after"}},
                ],
                "return_nodes": ["s1", "s2"],
            })
            check("DAG interpolates ${vars.*}...} templates cleanly and fails on pipeline timeout_ms",
                  tpl_res.get("ok") is True
                  and tpl_res.get("steps", {}).get("fn", {}).get("output") == "tpl-ok"
                  and to_res.get("ok") is False
                  and to_res.get("statuses", {}).get("s2") == "skipped",
                  repr((tpl_res, to_res)))
        finally:
            c.close()
    finally:
        g_srv.shutdown()
        g_srv.server_close()
        shutil.rmtree(tmp, ignore_errors=True)

    print(f"DAG summary: {failures} failure(s)")
    return 1 if failures else 0


if __name__ == "__main__":
    sys.exit(main())
