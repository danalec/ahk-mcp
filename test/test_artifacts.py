"""Gate 11 tests: Ephemeral Artifact Store, spill threshold, artifact_query (stats/slice/path/search),
inline bypass, LRU RAM cap eviction, cross-process --artifacts-dir persistence, and compact auto-spill."""
import json
import os
import shutil
import sys
import tempfile

HERE = os.path.dirname(os.path.abspath(__file__))
MOCK = os.path.join(HERE, "mock_mcp_server.py")
sys.path.insert(0, HERE)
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

    tmp = tempfile.mkdtemp(prefix="ahk-artifacts-")
    art_dir = os.path.join(tmp, "art_disk")
    empty_cfg = os.path.join(tmp, "empty.json")
    with open(empty_cfg, "w", encoding="utf-8") as f:
        json.dump({}, f)

    stdio_spec = {"command": sys.executable, "args": ["-I", "-u", MOCK, "--mode", "stdio"], "timeoutMs": 20000}

    try:
        # 1. Small inline vs large spill (built-in run(trace=true), trace_read, and upstream mock__echo)
        c = AggClient([
            "--config", empty_cfg,
            "--max-inline-bytes", "1024",
            "--max-artifact-bytes", "500000",
            "--artifacts-dir", art_dir,
            "--upstream", "mock=" + json.dumps(stdio_spec),
        ])
        try:
            small_r = c.tool("run", {"source": '#NoTrayIcon\nFileAppend("ok", "*")\n', "interpreter": "v2.1"})
            check("small output stays inline without spilled wrapper",
                  small_r.get("ok") is True and small_r.get("output") == "ok" and "spilled" not in small_r,
                  repr(small_r))

            # Large run(trace=true) -> spills
            tr_src = (
                "#NoTrayIcon\n"
                "total := 0\n"
                "Loop 200 {\n"
                "    total += A_Index\n"
                "    if (A_Index = 137)\n"
                "        marker_hit := 9999\n"
                "}\n"
                'FileAppend("sum=" total, "*")\n'
            )
            big_r = c.tool("run", {"source": tr_src, "interpreter": "v2.1", "trace": True})
            aid1 = big_r.get("artifactId", "")
            check("large run(trace=true) spills above --max-inline-bytes",
                  big_r.get("ok") is True and big_r.get("spilled") is True
                  and aid1.startswith("art-") and big_r.get("totalBytes", 0) > 1024
                  and big_r.get("stats", {}).get("eventCount", 0) >= 200
                  and len(big_r.get("summary", {}).get("head", [])) >= 1,
                  repr(big_r))

            # artifact_query: list & stats
            ql = c.tool("artifact_query", {"list": True})
            qs = c.tool("artifact_query", {"id": aid1, "mode": "stats"})
            check("artifact_query list and stats succeed",
                  ql.get("ok") is True and ql.get("count", 0) >= 1
                  and any(a["id"] == aid1 for a in ql.get("artifacts", []))
                  and qs.get("ok") is True and qs.get("stats", {}).get("eventCount", 0) >= 200,
                  repr((ql, qs)))

            # artifact_query: path (dot + bracket + slice range)
            qp1 = c.tool("artifact_query", {"id": aid1, "mode": "path", "path": "output"})
            qp2 = c.tool("artifact_query", {"id": aid1, "mode": "path", "path": "trace.events[0..3]"})
            check("artifact_query mode='path' resolves scalar and range selectors",
                  qp1.get("ok") is True and qp1.get("value") == "sum=20100"
                  and qp2.get("ok") is True and isinstance(qp2.get("value"), list) and len(qp2["value"]) == 3,
                  repr((qp1, qp2)))

            # artifact_query: slice
            qsl = c.tool("artifact_query", {"id": aid1, "mode": "slice", "path": "trace.events", "offset": 10, "limit": 5})
            check("artifact_query mode='slice' returns paged array items",
                  qsl.get("ok") is True and qsl.get("returned") == 5
                  and qsl.get("hasMore") is True and len(qsl.get("items", [])) == 5,
                  repr(qsl))

            # artifact_query: search (substring/BM25 and regex, plus invalid/complex regex handling)
            qsr1 = c.tool("artifact_query", {"id": aid1, "mode": "search", "query": "marker_hit", "limit": 5})
            qsr2 = c.tool("artifact_query", {"id": aid1, "mode": "search", "query": "line.*6|marker_hit", "regex": True, "limit": 5})
            qsr_bad = c.tool("artifact_query", {"id": aid1, "mode": "search", "query": "[unclosed(", "regex": True})
            long_re = "a" * 400 + "(b+)+" * 10
            qsr_complex = c.tool("artifact_query", {"id": aid1, "mode": "search", "query": long_re, "regex": True})
            check("artifact_query mode='search' passes BM25, regex, and invalid/complex regex handling",
                  qsr1.get("ok") is True and qsr1.get("totalMatches", 0) >= 1
                  and qsr2.get("ok") is True and qsr2.get("totalMatches", 0) >= 1
                  and qsr_bad.get("ok") is False
                  and isinstance(qsr_complex, dict) and "ok" in qsr_complex,
                  repr((qsr1, qsr2, qsr_bad, qsr_complex)))

            # Large trace_read spills too
            dl = c.tool("debug_launch", {"source": tr_src, "interpreter": "v2.1", "stop_on_entry": True, "trace": True})
            dsid = dl.get("sessionId")
            c.tool("debug_continue", {"session_id": dsid, "wait_ms": 5000})
            tr_spilled = c.tool("trace_read", {"session_id": dsid, "max_events": 200})
            c.tool("debug_terminate", {"session_id": dsid})
            check("large trace_read spills above --max-inline-bytes",
                  tr_spilled.get("spilled") is True and tr_spilled.get("artifactId", "").startswith("art-"),
                  repr(tr_spilled))

            # Upstream mock__echo spills when large; inline=True bypasses spill on both built-in & upstream
            lines_payload = "\n".join(f"log_line_{i:03d} value={i * 7}" for i in range(80))
            up_sp = c.raw_call("mock__echo", {"text": lines_payload})
            up_body = json.loads(up_sp["content"][0]["text"])
            up_aid = up_body.get("artifactId", "")
            up_line_slice = c.tool("artifact_query", {"id": up_aid, "mode": "slice", "offset": 5, "limit": 4})
            up_line_srch = c.tool("artifact_query", {"id": up_aid, "mode": "search", "query": "log_line_042"})

            big_inline_run = c.tool("run", {"source": tr_src, "interpreter": "v2.1", "trace": True, "inline": True})
            up_inline = c.raw_call("mock__echo", {"text": lines_payload, "inline": True})
            check("upstream spills + line slice/search work + inline=true bypasses spilling",
                  up_body.get("spilled") is True and up_aid.startswith("art-")
                  and up_line_slice.get("ok") is True and up_line_slice.get("kind") == "text"
                  and len(up_line_slice.get("lines", [])) == 4
                  and up_line_srch.get("totalMatches", 0) >= 1
                  and "spilled" not in big_inline_run and len(big_inline_run.get("trace", {}).get("events", [])) >= 200
                  and up_inline.get("content", [{}])[0].get("text", "").startswith("echo:log_line_000"),
                  repr((up_body, up_line_slice, up_line_srch)))
        finally:
            c.close()

        # 2. Cross-process persistence via --artifacts-dir
        c_reader = AggClient(["--config", empty_cfg, "--artifacts-dir", art_dir])
        try:
            q_disk = c_reader.tool("artifact_query", {"id": aid1, "mode": "path", "path": "output"})
            check("cross-process artifact handoff via --artifacts-dir",
                  q_disk.get("ok") is True and q_disk.get("value") == "sum=20100",
                  repr(q_disk))
        finally:
            c_reader.close()

        # 3. LRU eviction bounds RAM under maxTotalBytes
        c_lru = AggClient([
            "--config", empty_cfg,
            "--max-inline-bytes", "500",
            "--max-artifact-bytes", "6000",
            "--upstream", "mock=" + json.dumps(stdio_spec),
        ])
        try:
            aids = []
            for idx in range(4):
                txt = f"item_{idx}_" + ("Z" * 2400)
                r = c_lru.raw_call("mock__echo", {"text": txt})
                body = json.loads(r["content"][0]["text"])
                aids.append(body["artifactId"])
                if idx == 1:
                    # Touch art-0001 right after inserting art-0002 so art-0002 becomes LRU victim!
                    c_lru.tool("artifact_query", {"id": aids[0], "mode": "stats"})
            lst = c_lru.tool("artifact_query", {"list": True})
            live_ids = {a["id"] for a in lst.get("artifacts", [])}
            q_evicted = c_lru.tool("artifact_query", {"id": aids[1], "mode": "stats"})
            check("LRU eviction enforces maxTotalBytes and refreshes recency on access",
                  lst.get("totalBytes", 999999) <= 6000
                  and lst.get("evictions", 0) >= 2
                  and aids[1] not in live_ids
                  and aids[3] in live_ids
                  and q_evicted.get("ok") is False,
                  repr((aids, lst, q_evicted)))
        finally:
            c_lru.close()

        # 4. --tool-profile compact auto-enables default 12288-byte spill threshold
        c_cmp = AggClient(["--config", empty_cfg, "--tool-profile", "compact", "--upstream", "mock=" + json.dumps(stdio_spec)])
        try:
            r_small = c_cmp.tool("tool_call", {"name": "mock__echo", "arguments": {"text": "A" * 1000}})
            r_big = c_cmp.tool("tool_call", {"name": "mock__echo", "arguments": {"text": "B" * 14000}})
            check("compact profile enables default 12288-byte auto-spill",
                  "spilled" not in r_small and r_big.get("spilled") is True and r_big.get("totalBytes", 0) > 12288,
                  repr((r_small, r_big)))
        finally:
            c_cmp.close()
    finally:
        shutil.rmtree(tmp, ignore_errors=True)

    print(f"Artifacts summary: {failures} failure(s)")
    return 1 if failures else 0


if __name__ == "__main__":
    sys.exit(main())
