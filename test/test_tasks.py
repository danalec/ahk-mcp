"""Gate 24: async tasks (MCP 2025-11-25).

Task-augmented tools/call -> CreateTaskResult; tasks/get/list/cancel/result;
status notifications; spec error paths. Uses the v1 oracle (present on this
host) for a long-running cancellable task; a no-oracle tool for the fast path.
"""
import json
import os
import sys
import time

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
from test_protocol_ext import Client


def wait_terminal(c, task_id, timeout=30):
    deadline = time.time() + timeout
    while time.time() < deadline:
        r = c.call("tasks/get", {"taskId": task_id})
        if "error" in r:
            return r
        st = r["result"]["status"]
        if st in ("completed", "failed", "cancelled"):
            return r
        time.sleep(0.2)
    return {"error": {"message": "timeout waiting for terminal"}}


def main():
    failures = []

    def check(cond, label):
        print(("PASS" if cond else "FAIL") + ": " + label)
        if not cond:
            failures.append(label)

    c = Client(caps={"tasks": {}}, protocol="2025-11-25")
    try:
        # Fast task: tool_call -> version (no oracle needed).
        r = c.call("tools/call", {"name": "tool_call",
                                  "arguments": {"name": "version", "arguments": {}},
                                  "task": {"ttl": 60000}})
        task = r.get("result", {}).get("task")
        check(task is not None, "task-augmented tools/call returns CreateTaskResult")
        tid = task["taskId"]
        check(isinstance(tid, str) and len(tid) >= 16, "taskId is a high-entropy string")
        check(task["status"] in ("working", "completed"), "initial task status working/completed")
        check("createdAt" in task and "lastUpdatedAt" in task, "task has ISO timestamps")
        check(task.get("ttl") == 60000, "task ttl echoed")
        check("pollInterval" in task, "task pollInterval present")

        term = wait_terminal(c, tid)
        check(term.get("result", {}).get("status") == "completed", "fast task completes")

        res = c.call("tasks/result", {"taskId": tid})
        check("result" in res and "content" in res["result"], "tasks/result returns CallToolResult")
        meta = res["result"].get("_meta", {})
        check(meta.get("io.modelcontextprotocol/related-task", {}).get("taskId") == tid,
              "tasks/result carries related-task _meta")

        lst = c.call("tasks/list", {})["result"]
        check(any(t["taskId"] == tid for t in lst["tasks"]), "tasks/list includes the task")

        check(any(n["method"] == "notifications/tasks/status" and
                  n["params"]["taskId"] == tid for n in c.notifications),
              "notifications/tasks/status emitted")

        # Long cancellable task: run a v1 loop, cancel mid-flight.
        lr = c.call("tools/call", {"name": "run",
                                   "arguments": {"source": "#NoTrayIcon\nLoop\n{\n Sleep, 50\n}\n",
                                                 "interpreter": "v1", "timeout_ms": 8000},
                                   "task": {"ttl": 60000}})
        ltask = lr.get("result", {}).get("task")
        check(ltask is not None, "long task created")
        lid = ltask["taskId"]
        time.sleep(0.5)
        can = c.call("tasks/cancel", {"taskId": lid})
        check(can.get("result", {}).get("status") == "cancelled", "tasks/cancel -> cancelled")
        g = c.call("tasks/get", {"taskId": lid})
        check(g.get("result", {}).get("status") == "cancelled", "cancelled status persists")
        # Cancelling a terminal task is rejected (-32602).
        can2 = c.call("tasks/cancel", {"taskId": lid})
        check(can2.get("error", {}).get("code") == -32602, "negative: cancel terminal -> -32602")

        # Spec error paths.
        check(c.call("tasks/get", {"taskId": "nope"}).get("error", {}).get("code") == -32602,
              "negative: tasks/get unknown -> -32602")
        check(c.call("tasks/result", {"taskId": "nope"}).get("error", {}).get("code") == -32602,
              "negative: tasks/result unknown -> -32602")
        forb = c.call("tools/call", {"name": "version", "arguments": {}, "task": {}})
        check(forb.get("error", {}).get("code") == -32601,
              "negative: task on forbidden tool -> -32601")
    finally:
        c.close()

    print(f"\n{len(failures)} failure(s)")
    return 1 if failures else 0


if __name__ == "__main__":
    raise SystemExit(main())
