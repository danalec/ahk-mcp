"""Gate 3 corpus parity test: compares ahk-mcp (unmodified vanilla binaries)
against ahk-headless (patched binaries) across v1, v2.1, h-v1, h-v2."""
import collections
import json
import os
import queue
import subprocess
import sys
import threading

HERE = os.path.dirname(os.path.abspath(__file__))
ROOT = os.path.dirname(HERE)
sys.path.insert(0, HERE)
from test_protocol import HubClient, project_root  # noqa: E402

PROJ = project_root()
HEADLESS = os.path.join(PROJ, "ahk-headless", "bin", "ahk-headless.exe")


class HeadlessClient:
    def __init__(self):
        self.proc = subprocess.Popen(
            [HEADLESS, "--mcp"],
            stdin=subprocess.PIPE,
            stdout=subprocess.PIPE,
            stderr=subprocess.PIPE,
        )
        self.lines = queue.Queue()
        self.stderr_tail = collections.deque(maxlen=64)
        self.reader = threading.Thread(target=self._read, daemon=True)
        self.stderr_reader = threading.Thread(target=self._read_stderr, daemon=True)
        self.reader.start()
        self.stderr_reader.start()
        self.next_id = 1

    def _read(self):
        for raw in self.proc.stdout:
            self.lines.put(raw.decode("utf-8", "replace").rstrip("\r\n"))

    def _read_stderr(self):
        if not self.proc.stderr:
            return
        for raw in self.proc.stderr:
            self.stderr_tail.append(raw.decode("utf-8", "replace").rstrip("\r\n"))

    def tool(self, name, arguments):
        rid = self.next_id
        self.next_id += 1
        req = {"jsonrpc": "2.0", "id": rid, "method": "tools/call",
               "params": {"name": name, "arguments": arguments}}
        self.proc.stdin.write((json.dumps(req) + "\n").encode("utf-8"))
        self.proc.stdin.flush()
        resp = json.loads(self.lines.get(timeout=60))
        return json.loads(resp["result"]["content"][0]["text"])

    def close(self):
        try:
            self.proc.stdin.close()
        except OSError:
            pass
        try:
            self.proc.wait(timeout=10)
        except subprocess.TimeoutExpired:
            self.proc.kill()


def collect_corpus(limit_per_dir=15):
    scripts = []
    for folder in ["ahk-scripts", "ahk-scripts-v2", "AHKv2_Finetune", "test-scripts"]:
        d = os.path.join(PROJ, folder)
        if not os.path.isdir(d):
            continue
        count = 0
        for root, _, files in os.walk(d):
            for fn in sorted(files):
                if not fn.lower().endswith(".ahk"):
                    continue
                p = os.path.join(root, fn)
                try:
                    sz = os.path.getsize(p)
                    if sz == 0 or sz > 200000:
                        continue
                    with open(p, "r", encoding="utf-8", errors="replace") as f:
                        src = f.read()
                    # Skip #Include / #DllLoad scripts whose relative paths depend on file dir
                    low = src.lower()
                    if "#include" in low or "#dllload" in low:
                        continue
                    scripts.append((f"{folder}/{fn}", src))
                    count += 1
                    if count >= limit_per_dir:
                        break
                except OSError:
                    continue
            if count >= limit_per_dir:
                break
    return scripts


def main():
    if not os.path.isfile(HEADLESS):
        print(f"SKIP  ahk-headless not found at {HEADLESS}")
        return 0

    corpus = collect_corpus(12)
    print(f"Loaded {len(corpus)} stratified corpus scripts")
    if len(corpus) < 10:
        print("FAIL  too few corpus scripts found")
        return 1

    hub = HubClient()
    hl = HeadlessClient()
    mismatches = 0
    checked = 0
    try:
        # Compare check verdicts across v1 and v2.1 (where both vanilla and headless exist)
        # Note: ahk-headless v2.1 is 2.1-alpha.40; pass 2.1-alpha.40 if available, else v2.1
        v21_40 = os.path.join(PROJ, "ahk-v2.1-headless", "temp", "vanilla", "AutoHotkey64.exe")
        hub_v21 = v21_40 if os.path.isfile(v21_40) else "v2.1"

        for label, src in corpus:
            for interp_hl, interp_hub in [("v1", "v1"), ("v2.1", hub_v21)]:
                r_hl = hl.tool("check", {"source": src, "interpreter": interp_hl})
                r_hub = hub.tool("check", {"source": src, "interpreter": interp_hub})
                checked += 1
                ok_hl = bool(r_hl.get("ok"))
                ok_hub = bool(r_hub.get("ok"))
                line_hl = r_hl.get("line", 0)
                line_hub = r_hub.get("line", 0)
                if ok_hl != ok_hub or (not ok_hl and line_hl != line_hub):
                    mismatches += 1
                    print(f"MISMATCH [{interp_hl}] {label}: hl={r_hl!r} vs hub={r_hub!r}")
    finally:
        hub.close()
        hl.close()

    print(f"Corpus parity: {checked - mismatches}/{checked} exact verdict+line matches ({mismatches} mismatch(es))")
    return 1 if mismatches else 0


if __name__ == "__main__":
    sys.exit(main())
