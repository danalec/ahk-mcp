"""Gate 25: documentation search (doc_search) + ahk://docs/* resources.

Deterministic mechanics use a synthetic corpus (via AHK_MCP_DOCS_FILE). When the
real runtime-fetched corpus exists at oracles/docs/ahk_docs.json, live searches
against actual AutoHotkey v2 documentation are also exercised.
"""
import json
import os
import sys
import tempfile

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
from test_uia import HubClient, ROOT

SYNTH = {"entries": [
    {"name": "MsgBox", "kind": "Function", "description": "Display a message box",
     "signature": "MsgBox(Text, Title, Options)", "dialect": "v2"},
    {"name": "WinExist", "kind": "Function", "description": "Check if a window exists",
     "signature": "WinExist(WinTitle)", "dialect": "v2"},
    {"name": "A_Desktop", "kind": "Variable", "description": "Path to the desktop folder", "dialect": "v2"},
    {"name": "Gui", "kind": "Class", "description": "Graphical user interface class", "dialect": "v2"},
    {"name": "Show", "kind": "Method", "description": "Show a GUI window", "dialect": "v2"},
]}


def main():
    failures = []

    def check(cond, label):
        print(("PASS" if cond else "FAIL") + ": " + label)
        if not cond:
            failures.append(label)

    fd, corp = tempfile.mkstemp(prefix="ahk-docs-synth-", suffix=".json")
    os.write(fd, json.dumps(SYNTH).encode("utf-8"))
    os.close(fd)
    os.environ["AHK_MCP_DOCS_FILE"] = corp

    hub = HubClient()
    try:
        hub.call("initialize", {"protocolVersion": "2025-06-18", "capabilities": {},
                                "clientInfo": {"name": "docs-gate", "version": "1"}})
        tl = hub.call("tools/list")
        names = [t["name"] for t in tl["result"]["tools"]]
        check(len(names) == 62, f"tool count == 62 (got {len(names)})")
        check("doc_search" in names, "tool present: doc_search")

        r = hub.tool("doc_search", {"query": "MsgBox"})
        check(r.get("ok") is True and r["matches"][0]["name"] == "MsgBox", "doc_search ranks exact name first")
        check(r["matches"][0]["kind"] == "Function", "doc_search returns kind")
        r2 = hub.tool("doc_search", {"query": "window exists"})
        check(any(m["name"] == "WinExist" for m in r2.get("matches", [])), "doc_search matches description tokens")
        r3 = hub.tool("doc_search", {"query": "Desktop", "kind": "Variable"})
        check(any(m["name"] == "A_Desktop" for m in r3.get("matches", [])), "doc_search kind filter")
        r4 = hub.tool("doc_search", {"query": "zzzqqqxx"})
        check(r4.get("ok") is True and r4.get("total") == 0, "negative: nonsense query -> 0 matches")
        r5 = hub.tool("doc_search", {"query": "MsgBox", "corpus": "Z:\\nonexistent\\corpus.json"})
        check(r5.get("ok") is False and "hint" in r5, "negative: missing corpus -> error + fetch hint")
        r6 = hub.tool("doc_search", {})
        check(r6.get("ok") is False, "negative: doc_search without query rejected")

        rl = hub.call("resources/list")["result"]["resources"]
        check(any(x["uri"] == "ahk://docs/functions" for x in rl), "resources/list includes ahk://docs/functions")
        rr = hub.call("resources/read", {"uri": "ahk://docs/functions"})["result"]
        entries = json.loads(rr["contents"][0]["text"]).get("entries", [])
        check(any(e["name"] == "MsgBox" for e in entries), "resources/read ahk://docs/functions")
        rv = hub.call("resources/read", {"uri": "ahk://docs/variables"})["result"]
        ventries = json.loads(rv["contents"][0]["text"]).get("entries", [])
        check(any(e["name"] == "A_Desktop" for e in ventries), "resources/read ahk://docs/variables")
        bad = hub.call("resources/read", {"uri": "ahk://docs/nope"})
        check("error" in bad, "negative: unknown docs resource errors")
    finally:
        hub.close()
        os.environ.pop("AHK_MCP_DOCS_FILE", None)
        os.remove(corp)

    # Live proof against the real runtime-fetched corpus, if present.
    real = os.path.join(ROOT, "oracles", "docs", "ahk_docs.json")
    if os.path.isfile(real):
        hub2 = HubClient()
        try:
            hub2.call("initialize", {"protocolVersion": "2025-06-18", "capabilities": {},
                                     "clientInfo": {"name": "docs-live", "version": "1"}})
            live = hub2.tool("doc_search", {"query": "MsgBox"})
            check(live.get("ok") is True and any(m["name"] == "MsgBox" for m in live.get("matches", [])),
                  "LIVE: real corpus doc_search finds MsgBox")
            live2 = hub2.tool("doc_search", {"query": "WinExist"})
            check(any(m["name"] == "WinExist" for m in live2.get("matches", [])),
                  "LIVE: real corpus doc_search finds WinExist")
            lr = hub2.call("resources/read", {"uri": "ahk://docs/variables"})["result"]
            lv = json.loads(lr["contents"][0]["text"]).get("entries", [])
            check(len(lv) > 10, "LIVE: real corpus variables resource populated")
        finally:
            hub2.close()
    else:
        print("SKIP: live corpus not fetched (oracles/docs/ahk_docs.json absent)")

    print(f"\n{len(failures)} failure(s)")
    return 1 if failures else 0


if __name__ == "__main__":
    raise SystemExit(main())
