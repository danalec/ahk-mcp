"""Gate 28: file tools (allowlist + symlink guard), active-file, VS Code problems.

Uses a temporary allowed root via AHK_MCP_ALLOWED_DIRS. Negative controls prove
the allowlist rejects escapes and that edits refuse ambiguity / silent overwrite.
"""
import os
import sys
import tempfile

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
from test_uia import HubClient


def main():
    failures = []

    def check(cond, label):
        print(("PASS" if cond else "FAIL") + ": " + label)
        if not cond:
            failures.append(label)

    root = tempfile.mkdtemp(prefix="ahk-files-")
    os.environ["AHK_MCP_ALLOWED_DIRS"] = root
    f = os.path.join(root, "a.ahk")

    hub = HubClient()
    try:
        hub.call("initialize", {"protocolVersion": "2025-06-18", "capabilities": {},
                                "clientInfo": {"name": "files-gate", "version": "1"}})
        names = [t["name"] for t in hub.call("tools/list")["result"]["tools"]]
        check(len(names) == 73, f"tool count == 73 (got {len(names)})")
        for t in ("file_view", "file_list", "file_create", "file_edit", "active_file",
                  "vscode_open", "vscode_problems"):
            check(t in names, f"tool present: {t}")

        cr = hub.tool("file_create", {"file": f, "content": "MsgBox(\"hi\")\nMsgBox(\"hi\")\n"})
        check(cr.get("ok") is True and os.path.isfile(f), "file_create writes file")
        vw = hub.tool("file_view", {"file": f})
        check(vw.get("ok") is True and vw.get("content", "").count("MsgBox") == 2, "file_view reads content")

        ed = hub.tool("file_edit", {"file": f, "old_string": "MsgBox(\"hi\")", "new_string": "MsgBox(\"yo\")"})
        check(ed.get("ok") is False, "negative: ambiguous edit rejected without replace_all")
        ed2 = hub.tool("file_edit", {"file": f, "old_string": "MsgBox(\"hi\")",
                                     "new_string": "MsgBox(\"yo\")", "replace_all": True})
        check(ed2.get("ok") is True and ed2.get("replacements") == 2, "replace_all edits both")
        ed3 = hub.tool("file_edit", {"file": f, "old_string": "nomatch", "new_string": "x"})
        check(ed3.get("ok") is False, "negative: old_string not found rejected")

        cr2 = hub.tool("file_create", {"file": f, "content": "x"})
        check(cr2.get("ok") is False, "negative: create refuses silent overwrite")
        cr3 = hub.tool("file_create", {"file": f, "content": "x", "overwrite": True})
        check(cr3.get("ok") is True, "create overwrite:true succeeds")

        ls = hub.tool("file_list", {"dir": root})
        check(ls.get("ok") is True and any(e["name"] == "a.ahk" for e in ls.get("entries", [])),
              "file_list lists directory")

        af = hub.tool("active_file", {"action": "set", "file": f})
        check(af.get("ok") is True and af.get("activeFile") == f, "active_file set")
        afg = hub.tool("active_file", {"action": "get"})
        check(afg.get("activeFile") == f, "active_file get")

        # allowlist escape rejected
        esc = hub.tool("file_view", {"file": "C:\\Windows\\win.ini"})
        check(esc.get("ok") is False and "allowed" in esc.get("error", ""),
              "negative: path outside allowed roots rejected")
        esc2 = hub.tool("file_create", {"file": "C:\\Windows\\ahk-mcp-nope.txt", "content": "x"})
        check(esc2.get("ok") is False, "negative: create outside allowed roots rejected")

        vp = hub.tool("vscode_problems", {"file": f})
        check(vp.get("ok") is True and "diagnostics" in vp, "vscode_problems returns diagnostics")
        vo = hub.tool("vscode_open", {"file": "C:\\Windows\\win.ini"})
        check(vo.get("ok") is False, "negative: vscode_open outside allowed roots rejected")

        # symlink guard (best-effort; needs privilege to create symlinks on Windows)
        try:
            link = os.path.join(root, "link.ini")
            os.symlink("C:\\Windows\\win.ini", link)
            sl = hub.tool("file_view", {"file": link})
            check(sl.get("ok") is False, "negative: symlink escaping root rejected")
            os.remove(link)
        except (OSError, NotImplementedError):
            print("SKIP: symlink creation not permitted (guard implemented, not live-tested)")
    finally:
        hub.close()
        os.environ.pop("AHK_MCP_ALLOWED_DIRS", None)

    print(f"\n{len(failures)} failure(s)")
    return 1 if failures else 0


if __name__ == "__main__":
    raise SystemExit(main())
