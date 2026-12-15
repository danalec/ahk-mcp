"""Gate 1 protocol, pipe-capacity, args-fidelity, and multi-oracle parity tests."""
import atexit
import ctypes
from ctypes import wintypes as wt
import collections
import json
import os
import queue
import subprocess
import sys
import tempfile
import threading
import time

HERE = os.path.dirname(os.path.abspath(__file__))
ROOT = os.path.dirname(HERE)
HUB = os.path.join(ROOT, "bin", "ahk-mcp.exe")


def project_root():
    """Resolve ahk-project even from a git worktree.

    ROOT may be ahk-mcp/.worktrees/<name>; walk up to the directory that contains
    the ahk-mcp checkout (ahk-project). Falls back to dirname(ROOT).
    """
    base = ROOT
    for _ in range(8):
        if os.path.isdir(os.path.join(base, "ahk-mcp")):
            return base
        parent = os.path.dirname(base)
        if parent == base:
            break
        base = parent
    return os.path.dirname(ROOT)


def find_rust_ahk():
    """Locate the Rust ahk interpreter from the main project root (worktree-safe)."""
    proj = project_root()
    for name in ("ahk", "ahk-security-3lite"):
        p = os.path.join(proj, name, "target", "release", "ahk.exe")
        if os.path.isfile(p):
            return p
    return ""


def find_oracles_dir():
    """Nearest ancestor of ROOT that owns an oracles/ directory (the main checkout)."""
    base = ROOT
    for _ in range(8):
        cand = os.path.join(base, "oracles")
        if os.path.isdir(cand):
            return cand
        parent = os.path.dirname(base)
        if parent == base:
            break
        base = parent
    return os.path.join(ROOT, "oracles")

_EMPTY_CFG_PATH = None


def _get_empty_cfg():
    global _EMPTY_CFG_PATH
    if _EMPTY_CFG_PATH and os.path.isfile(_EMPTY_CFG_PATH):
        return _EMPTY_CFG_PATH
    fd, path = tempfile.mkstemp(prefix="ahk-mcp-test-empty-", suffix=".json")
    os.write(fd, b"{}")
    os.close(fd)
    _EMPTY_CFG_PATH = path
    atexit.register(lambda: os.path.exists(path) and os.remove(path))
    return _EMPTY_CFG_PATH


class HubClient:
    def __init__(self, extra_args=None, env=None):
        argv = [HUB] + (extra_args or [])
        has_cfg_arg = "--config" in argv
        has_env_cfg = (env is not None and "AHK_MCP_CONFIG" in env)
        merged_env = None
        if env is not None or (not has_cfg_arg and not has_env_cfg):
            merged_env = os.environ.copy()
            if env is not None:
                for k, v in env.items():
                    if v is None:
                        merged_env.pop(k, None)
                    else:
                        merged_env[k] = v
            if not has_cfg_arg and not has_env_cfg and "AHK_MCP_CONFIG" not in merged_env:
                merged_env["AHK_MCP_CONFIG"] = _get_empty_cfg()
        self.proc = subprocess.Popen(
            argv,
            stdin=subprocess.PIPE,
            stdout=subprocess.PIPE,
            stderr=subprocess.PIPE,
            env=merged_env,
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

    def send_raw(self, text):
        self.proc.stdin.write((text + "\n").encode("utf-8"))
        self.proc.stdin.flush()

    def recv(self, timeout=15):
        return self.lines.get(timeout=timeout)

    def call(self, method, params=None, req_id=None, timeout=60):
        rid = self.next_id if req_id is None else req_id
        if req_id is None:
            self.next_id += 1
        req = {"jsonrpc": "2.0", "id": rid, "method": method}
        if params is not None:
            req["params"] = params
        self.send_raw(json.dumps(req))
        line = self.recv(timeout=timeout)
        return json.loads(line)

    def tool(self, name, arguments=None, timeout=60):
        resp = self.call("tools/call", {"name": name, "arguments": arguments or {}}, timeout=timeout)
        if "error" in resp:
            return {"rpc_error": resp["error"]}
        return json.loads(resp["result"]["content"][0]["text"])

    def close(self):
        try:
            self.proc.stdin.close()
        except OSError:
            pass
        try:
            self.proc.wait(timeout=15)
        except subprocess.TimeoutExpired:
            self.proc.kill()


def units_of(text):
    data = text.encode("utf-16-le")
    return [data[i] | (data[i + 1] << 8) for i in range(0, len(data), 2)]


def vanilla_ignores_mcp(exe_path):
    user32 = ctypes.WinDLL("user32", use_last_error=True)
    kernel32 = ctypes.WinDLL("kernel32", use_last_error=True)
    name = f"ahk-mcp-ctrl-{os.getpid()}"
    desk = user32.CreateDesktopW(name, None, None, 0, 0x10000000, None)
    if not desk:
        return False

    class STARTUPINFOW(ctypes.Structure):
        _fields_ = [("cb", wt.DWORD), ("lpReserved", wt.LPWSTR), ("lpDesktop", wt.LPWSTR),
                    ("lpTitle", wt.LPWSTR), ("dwX", wt.DWORD), ("dwY", wt.DWORD),
                    ("dwXSize", wt.DWORD), ("dwYSize", wt.DWORD), ("dwXCountChars", wt.DWORD),
                    ("dwYCountChars", wt.DWORD), ("dwFillAttribute", wt.DWORD),
                    ("dwFlags", wt.DWORD), ("wShowWindow", wt.WORD), ("cbReserved2", wt.WORD),
                    ("lpReserved2", wt.LPVOID), ("hStdInput", wt.HANDLE),
                    ("hStdOutput", wt.HANDLE), ("hStdError", wt.HANDLE)]

    class PROCESS_INFORMATION(ctypes.Structure):
        _fields_ = [("hProcess", wt.HANDLE), ("hThread", wt.HANDLE),
                    ("dwProcessId", wt.DWORD), ("dwThreadId", wt.DWORD)]

    si = STARTUPINFOW()
    si.cb = ctypes.sizeof(STARTUPINFOW)
    si.lpDesktop = name
    si.dwFlags = 0x00000100
    si.wShowWindow = 0
    pi = PROCESS_INFORMATION()
    cmd = subprocess.list2cmdline([exe_path, "--mcp"])
    ok = kernel32.CreateProcessW(None, cmd, None, None, False, 0, None, None, ctypes.byref(si), ctypes.byref(pi))
    if not ok:
        user32.CloseDesktop(desk)
        return False
    deadline = time.time() + 1.5
    while time.time() < deadline:
        if kernel32.WaitForSingleObject(pi.hProcess, 0) == 0:
            break
        time.sleep(0.05)
    still_waiting_dialog = kernel32.WaitForSingleObject(pi.hProcess, 0) != 0
    kernel32.TerminateProcess(pi.hProcess, 1)
    kernel32.CloseHandle(pi.hProcess)
    kernel32.CloseHandle(pi.hThread)
    user32.CloseDesktop(desk)
    return still_waiting_dialog


def main():
    if not os.path.isfile(HUB):
        print(f"MISSING HUB: {HUB}")
        return 2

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
        # 1. Initialize & echo string/int IDs verbatim
        init = c.call("initialize", {"protocolVersion": "2025-03-26", "capabilities": {},
                                     "clientInfo": {"name": "proto-gate", "version": "1"}}, req_id="init-1")
        r = init.get("result", {})
        check("initialize",
              init.get("id") == "init-1"
              and r.get("protocolVersion") == "2025-03-26"
              and r.get("serverInfo", {}).get("name") == "ahk-mcp",
              repr(init))

        # 2. Notifications MUST NOT be answered or execute tools
        c.send_raw(json.dumps({"jsonrpc": "2.0", "method": "notifications/initialized"}))
        c.send_raw(json.dumps({"jsonrpc": "2.0", "method": "tools/call",
                               "params": {"name": "run", "arguments": {"source": 'FileAppend("BAD", "*")'}}}))
        ping = c.call("ping", req_id=99)
        check("notifications ignored", ping.get("id") == 99 and ping.get("result") == {}, repr(ping))

        # 3. Malformed JSON -> -32700, unknown method -> -32601
        c.send_raw("{not valid json")
        bad_json = json.loads(c.recv())
        check("malformed json -32700", bad_json.get("error", {}).get("code") == -32700, repr(bad_json))

        unk = c.call("nonexistent/method")
        check("unknown method -32601", unk.get("error", {}).get("code") == -32601, repr(unk))

        # 4. Version discovers multiple oracles (x64 & x86) and exposes latest SHA-256 registry
        ver = c.tool("version")
        oracles = ver.get("oracles", {})
        check("version discovers oracles",
              ver.get("ok") is True and len(oracles) >= 4,
              repr(list(oracles.keys())))
        latest_map = ver.get("latestChecksums", {})
        expected_latest_keys = {"v1", "v1-x86", "v2", "v2-x86", "v2.1", "v2.1-x86", "h-v1", "h-v1-x86", "h-v2", "h-v2-x86"}
        check("latestChecksums covers all 10 targets",
              expected_latest_keys.issubset(set(latest_map.keys()))
              and all(len(latest_map[k].get("sha256", "")) == 64 for k in expected_latest_keys),
              repr(list(latest_map.keys())))
        check("discovered oracles report checksum metadata",
              all("checksumMatched" in info and "isLatestChecksum" in info for info in oracles.values()),
              repr(oracles))

        # 4b. Non-redistribution check: zero vanilla binaries or installers tracked in git
        try:
            ls_out = subprocess.check_output(["git", "ls-files"], cwd=ROOT, text=True)
            tracked_bins = [
                line for line in ls_out.splitlines()
                if line.lower().endswith((".exe", ".dll", ".zip", ".7z", ".msi", ".cab"))
            ]
            check("no binaries tracked in git", len(tracked_bins) == 0, repr(tracked_bins))
        except Exception as exc:
            check("no binaries tracked in git", False, str(exc))

        # 5. Check & Run on x64 and x86 oracles
        for o_name in ["v2.1", "v2.1-x86", "v1", "v1-x86", "h-v1", "h-v2"]:
            if o_name not in oracles:
                continue
            is_v1 = o_name.startswith("v1") or o_name.startswith("h-v1")
            src_ok = "#NoTrayIcon\nFileAppend, hi-%s, *\n" % o_name if is_v1 else '#NoTrayIcon\nFileAppend("hi-%s", "*")\n' % o_name
            chk = c.tool("check", {"source": src_ok, "interpreter": o_name})
            check(f"check ok [{o_name}]", chk.get("ok") is True, repr(chk))
            run_r = c.tool("run", {"source": src_ok, "interpreter": o_name})
            check(f"run output [{o_name}]",
                  run_r.get("ok") is True and run_r.get("output") == f"hi-{o_name}" and run_r.get("desktopLeaks") == 0,
                  repr(run_r))

        # 6. Check with side effect does NOT execute
        chk_se = c.tool("check", {"source": '#NoTrayIcon\nFileAppend("LEAK", "*")\n', "interpreter": "v2.1"})
        check("check v2.1 no side effect", chk_se.get("ok") is True, repr(chk_se))

        # 7. Check syntax error line & column
        chk_err = c.tool("check", {"source": "f()\n{\n    x := (1 +\n}\n", "interpreter": "v2.1"})
        check("check error line", chk_err.get("ok") is False and chk_err.get("line", 0) >= 3, repr(chk_err))

        # 8. Large 55KB source & 220KB stdout pipe capacity
        big_comments = "; " + ("x" * 100 + "\n") * 550
        big_src = big_comments + '#NoTrayIcon\nLoop 2200\n    FileAppend("0123456789012345678901234567890123456789012345678901234567890123456789012345678901234567890123456789", "*")\n'
        big_res = c.tool("run", {"source": big_src, "interpreter": "v2.1"})
        check("large 55KB src / 220KB out",
              big_res.get("ok") is True and len(big_res.get("output", "")) == 220000,
              f"len={len(big_res.get('output', ''))}")

        # 9. Exact A_Args fidelity (spaces, quotes, backslashes, empty, switch, unicode, emoji)
        args_script = (
            "#NoTrayIcon\n"
            'out := "len=" A_Args.Length "`n"\n'
            "for i, a in A_Args {\n"
            "    b := Buffer((StrLen(a) + 1) * 2, 0)\n"
            "    StrPut(a, b)\n"
            '    u := ""\n'
            "    Loop StrLen(a)\n"
            '        u .= (A_Index = 1 ? "" : ",") NumGet(b, (A_Index - 1) * 2, "UShort")\n'
            '    out .= i "=" u "`n"\n'
            "}\n"
            'FileAppend(out, "*")\n'
        )
        test_args = ["um", "dois tres", "", 'a"b', "c\\", "/validate", "áé", "😀"]
        expected = [f"len={len(test_args)}"] + [
            f"{i}=" + ",".join(str(u) for u in units_of(a)) for i, a in enumerate(test_args, 1)
        ]
        ares = c.tool("run", {"source": args_script, "args": test_args, "interpreter": "v2.1"})
        got_lines = [l for l in ares.get("output", "").split("\n") if l != ""]
        check("A_Args exact fidelity", got_lines == expected, repr(got_lines))

        # 10. Auto dialect routing (#Requires & ambiguity)
        auto_v1 = c.tool("check", {"source": "#Requires AutoHotkey v1.1\nMsgBox, hi\n"})
        check("auto #Requires v1", auto_v1.get("ok") is True and auto_v1.get("interpreter") == "v1", repr(auto_v1))

        auto_ambig = c.tool("check", {"source": 'MsgBox "hi"\n'})
        check("auto ambiguous both dialects",
              auto_ambig.get("ok") is True and auto_ambig.get("ambiguous") is True and len(auto_ambig.get("loads_in", [])) >= 2,
              repr(auto_ambig))

        # 11. Control: unmodified oracle does NOT answer --mcp
        if "v2.1" in oracles:
            v21_path = oracles["v2.1"]["path"]
            check("control: vanilla oracle ignores --mcp", vanilla_ignores_mcp(v21_path), v21_path)
    finally:
        c.close()

    print(f"Protocol summary: {failures} failure(s)")
    return 1 if failures else 0


if __name__ == "__main__":
    sys.exit(main())
