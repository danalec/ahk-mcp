"""Gate 22: clean-room source navigation (navigate tool).

Proves the LSP client against the real THQBY v2 server (runtime-fetched into
gitignored oracles/lsp, spawned as a separate process) AND the approximate
text-search fallback. Rename must stay preview-only (no file writes).
"""
import json
import os
import sys
import tempfile

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
from test_uia import HubClient, ROOT

SCRIPT = '''#Requires AutoHotkey v2.0
greet(name) {
    msg := "Hello " name
    MsgBox msg
}
class Greeter {
    Hello() {
        return "hi"
    }
}
^g::greet("world")
'''


def main():
    failures = []

    def check(cond, label):
        print(("PASS" if cond else "FAIL") + ": " + label)
        if not cond:
            failures.append(label)

    fd, path = tempfile.mkstemp(prefix="ahk-nav-", suffix=".ahk")
    os.write(fd, SCRIPT.encode("utf-8"))
    os.close(fd)
    lines = SCRIPT.split("\n")
    def_line = next(i for i, l in enumerate(lines) if l.startswith("greet(")) + 1
    call_line = next(i for i, l in enumerate(lines) if "greet(\"world\")" in l) + 1
    call_char = lines[call_line - 1].index("greet") + 1

    hub = HubClient()
    try:
        hub.call("initialize", {"protocolVersion": "2025-03-26", "capabilities": {},
                                "clientInfo": {"name": "nav-gate", "version": "1"}})
        tl = hub.call("tools/list")
        names = [t["name"] for t in tl["result"]["tools"]]
        check(len(names) == 73, f"tools/list count == 73 (got {len(names)})")
        check("navigate" in names, "tool present: navigate")

        # --- live THQBY LSP (auto-discovered from oracles/lsp) ---
        sym = hub.tool("navigate", {"action": "symbols", "file": path}, timeout=90)
        print("  symbols engine:", sym.get("engine"), "approx:", sym.get("approximate"))
        check(sym.get("ok") is True, "live symbols ok")
        check(sym.get("engine") == "thqby-lsp", "live engine is thqby-lsp")
        snames = {s["name"] for s in sym.get("symbols", [])}
        check("greet" in snames, "live symbols include greet")
        check("Greeter" in snames, "live symbols include Greeter")

        dfn = hub.tool("navigate", {"action": "definition", "file": path,
                                    "line": call_line, "character": call_char}, timeout=60)
        check(dfn.get("ok") is True, "live definition ok")
        dlocs = dfn.get("locations", [])
        check(any(l.get("line") == def_line for l in dlocs),
              f"live definition points to greet decl (line {def_line})")

        refs = hub.tool("navigate", {"action": "references", "file": path,
                                     "line": call_line, "character": call_char}, timeout=60)
        check(refs.get("ok") is True and len(refs.get("locations", [])) >= 2,
              "live references >= 2 (decl + call)")

        hov = hub.tool("navigate", {"action": "hover", "file": path,
                                    "line": def_line, "character": 1}, timeout=60)
        check(hov.get("ok") is True and bool(hov.get("contents")), "live hover has contents")

        ren = hub.tool("navigate", {"action": "rename", "file": path,
                                    "line": 3, "character": 5,
                                    "new_name": "text"}, timeout=60)
        check(ren.get("ok") is True and ren.get("applied") is False, "rename is preview-only")
        check(len(ren.get("changes", [])) >= 1, "rename preview has changes")
        n_edits = sum(len(c.get("edits", [])) for c in ren.get("changes", []))
        check(n_edits >= 2, f"rename preview covers both msg occurrences (got {n_edits})")
        with open(path, "r", encoding="utf-8") as f:
            check("msg :=" in f.read(), "rename did NOT write the file")

        # --- approximate fallback (force a nonexistent node) ---
        fb = hub.tool("navigate", {"action": "symbols", "file": path,
                                   "engine": "text"}, timeout=60)
        check(fb.get("ok") is True and fb.get("approximate") is True, "fallback marked approximate")
        check(fb.get("engine") == "text-search", "fallback engine is text-search")
        check(any(s["name"] == "greet" for s in fb.get("symbols", [])), "fallback finds greet")

        # --- negative controls ---
        bad = hub.tool("navigate", {"action": "bogus", "file": path})
        check(bad.get("ok") is False, "negative: unknown action rejected")
        norename = hub.tool("navigate", {"action": "rename", "file": path,
                                         "line": call_line, "character": call_char})
        check(norename.get("ok") is False, "negative: rename without new_name rejected")
    finally:
        hub.close()
        os.remove(path)

    print(f"\n{len(failures)} failure(s)")
    return 1 if failures else 0


if __name__ == "__main__":
    raise SystemExit(main())
