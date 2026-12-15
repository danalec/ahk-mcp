"""Gate 29: watch-mode validation (watch_validate) and navigate rename apply.

Uses a temporary allowed root. rename apply writes through the path policy;
watch_validate re-runs check when the file's mtime changes.
"""
import os
import sys
import tempfile
import time

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
from test_uia import HubClient

SCRIPT = '#Requires AutoHotkey v2.0\ngreet(name) {\n    msg := "Hello " name\n    MsgBox msg\n}\n'


def main():
    failures = []

    def check(cond, label):
        print(("PASS" if cond else "FAIL") + ": " + label)
        if not cond:
            failures.append(label)

    root = tempfile.mkdtemp(prefix="ahk-watch-")
    os.environ["AHK_MCP_ALLOWED_DIRS"] = root
    f = os.path.join(root, "s.ahk")
    with open(f, "w", encoding="utf-8") as fh:
        fh.write(SCRIPT)

    hub = HubClient()
    try:
        hub.call("initialize", {"protocolVersion": "2025-06-18", "capabilities": {},
                                "clientInfo": {"name": "watch-gate", "version": "1"}})
        names = [t["name"] for t in hub.call("tools/list")["result"]["tools"]]
        check(len(names) == 72, f"tool count == 72 (got {len(names)})")
        check("watch_validate" in names, "tool present: watch_validate")

        # rename apply (THQBY server fetched into oracles/lsp)
        ren = hub.tool("navigate", {"action": "rename", "file": f, "line": 3,
                                    "character": 5, "new_name": "text", "apply": True}, timeout=90)
        if ren.get("engine") == "thqby-lsp":
            check(ren.get("applied") is True and ren.get("filesWritten") == 1,
                  "rename apply writes the file")
            with open(f, encoding="utf-8") as fh:
                content = fh.read()
            check("text :=" in content and "MsgBox text" in content, "rename apply replaced msg->text")
            # restore for watch test
            with open(f, "w", encoding="utf-8") as fh:
                fh.write(SCRIPT)
        else:
            print("SKIP: rename apply (no THQBY server; engine=%s)" % ren.get("engine"))

        # watch validation
        st = hub.tool("watch_validate", {"action": "start", "file": f})
        check(st.get("ok") is True and st.get("watching") is True, "watch start")
        time.sleep(0.8)
        stat = hub.tool("watch_validate", {"action": "status", "file": f})
        w = stat.get("watches", [])
        check(len(w) == 1 and "lastCheck" in w[0], "watch status has initial check")
        check(w[0]["lastCheck"].get("ok") is True, "initial check ok for valid script")

        # introduce an error; watcher should re-check
        with open(f, "w", encoding="utf-8") as fh:
            fh.write('#Requires AutoHotkey v2.0\nMsgBox(\n')
        time.sleep(1.4)
        stat2 = hub.tool("watch_validate", {"action": "status", "file": f})
        lc = stat2["watches"][0]["lastCheck"]
        check(lc.get("ok") is False or lc.get("error") or lc.get("errors"),
              "watch re-checks and reports the new error")

        stop = hub.tool("watch_validate", {"action": "stop", "file": f})
        check(stop.get("ok") is True and stop.get("watching") is False, "watch stop")

        # negatives
        bad = hub.tool("watch_validate", {"action": "start", "file": "C:\\Windows\\win.ini"})
        check(bad.get("ok") is False, "negative: watch outside allowed roots rejected")
        bad2 = hub.tool("watch_validate", {"action": "stop", "file": f})
        check(bad2.get("ok") is False, "negative: stop when not watching rejected")
    finally:
        hub.close()
        os.environ.pop("AHK_MCP_ALLOWED_DIRS", None)

    print(f"\n{len(failures)} failure(s)")
    return 1 if failures else 0


if __name__ == "__main__":
    raise SystemExit(main())
