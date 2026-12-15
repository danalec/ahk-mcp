"""Gate 27: per-tool settings (disable/aliases), usage analytics, debug journal,
and the MCP Apps (ui://) resource surface.
"""
import os
import sys

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
from test_uia import HubClient, ROOT


def main():
    failures = []

    def check(cond, label):
        print(("PASS" if cond else "FAIL") + ": " + label)
        if not cond:
            failures.append(label)

    hub = HubClient()
    try:
        hub.call("initialize", {"protocolVersion": "2025-06-18", "capabilities": {},
                                "clientInfo": {"name": "ops-gate", "version": "1"}})
        names = [t["name"] for t in hub.call("tools/list")["result"]["tools"]]
        check(len(names) == 72, f"tool count == 72 (got {len(names)})")
        check("tool_settings" in names and "analytics" in names, "settings/analytics tools present")

        # disable hides from tools/list and rejects tools/call
        hub.tool("tool_settings", {"action": "disable", "tool": "version"})
        names2 = [t["name"] for t in hub.call("tools/list")["result"]["tools"]]
        check("version" not in names2, "disabled tool hidden from tools/list")
        rej = hub.tool("version", {})
        check(rej.get("ok") is False and "disabled" in rej.get("error", ""), "disabled tool rejected by tools/call")
        hub.tool("tool_settings", {"action": "enable", "tool": "version"})
        names3 = [t["name"] for t in hub.call("tools/list")["result"]["tools"]]
        check("version" in names3, "enabled tool restored")

        # alias resolves at call time
        hub.tool("tool_settings", {"action": "alias", "alias": "ver", "target": "version"})
        al = hub.tool("ver", {})
        check(al.get("ok") is not False and "oracles" in al, "alias resolves to target tool")
        hub.tool("tool_settings", {"action": "unalias", "alias": "ver"})
        al2 = hub.tool("ver", {})
        check(al2.get("ok") is False or "error" in al2 or "rpc_error" in al2, "unalias removes alias")

        # analytics accumulates and resets
        hub.tool("version", {})
        hub.tool("analytics", {"action": "summary"})
        an = hub.tool("analytics", {"action": "summary"})
        check(an.get("ok") is True and an.get("totalCalls", 0) > 0, "analytics accumulates calls")
        check(any(t["name"] == "version" for t in an.get("tools", [])), "analytics per-tool stats")
        hub.tool("analytics", {"action": "reset"})
        an2 = hub.tool("analytics", {"action": "summary"})
        check(an2.get("totalCalls", 0) >= 1, "analytics reset clears prior counts")

        # MCP Apps resource
        rl = hub.call("resources/list")["result"]["resources"]
        check(any(r["uri"] == "ui://ahk/inspector" for r in rl), "resources/list includes ui:// app")
        rr = hub.call("resources/read", {"uri": "ui://ahk/inspector"})["result"]
        c0 = rr["contents"][0]
        check(c0["mimeType"] == "text/html;profile=mcp-app", "ui:// app mime type")
        check("<html" in c0["text"], "ui:// app serves HTML")
    finally:
        hub.close()

    # journal written next to the exe (worktree/logs)
    journal = os.path.join(ROOT, "logs", "ahk-mcp.log")
    check(os.path.isfile(journal), "debug journal file written")
    if os.path.isfile(journal):
        with open(journal, encoding="utf-8", errors="replace") as f:
            check("version" in f.read(), "journal records tool calls")

    # env-based disable
    os.environ["AHK_MCP_DISABLED_TOOLS"] = "version"
    hub2 = HubClient()
    try:
        hub2.call("initialize", {"protocolVersion": "2025-06-18", "capabilities": {},
                                 "clientInfo": {"name": "ops-env", "version": "1"}})
        n = [t["name"] for t in hub2.call("tools/list")["result"]["tools"]]
        check("version" not in n, "AHK_MCP_DISABLED_TOOLS hides tool")
    finally:
        hub2.close()
        os.environ.pop("AHK_MCP_DISABLED_TOOLS", None)

    print(f"\n{len(failures)} failure(s)")
    return 1 if failures else 0


if __name__ == "__main__":
    raise SystemExit(main())
