"""Gate 21: read-only UI Automation inspector (uia_* tools).

Creates a real Win32 window with a BUTTON whose wndproc counts clicks, then
exercises every uia_* tool against the live tree. The click counter is the
negative control for the read-only guarantee: after all inspection calls it
must still be zero (no pattern was ever invoked, no input sent).
"""
import ctypes
import json
import os
import queue
import subprocess
import threading
import time
from ctypes import wintypes as wt

HERE = os.path.dirname(os.path.abspath(__file__))
ROOT = os.path.dirname(HERE)
HUB = os.path.join(ROOT, "bin", "ahk-mcp.exe")

user32 = ctypes.WinDLL("user32", use_last_error=True)
kernel32 = ctypes.WinDLL("kernel32", use_last_error=True)

LRESULT = ctypes.c_ssize_t
WPARAM = ctypes.c_size_t
LPARAM = ctypes.c_ssize_t
WNDPROC = ctypes.WINFUNCTYPE(LRESULT, wt.HWND, wt.UINT, WPARAM, LPARAM)


class WNDCLASSW(ctypes.Structure):
    _fields_ = [
        ("style", wt.UINT),
        ("lpfnWndProc", WNDPROC),
        ("cbClsExtra", ctypes.c_int),
        ("cbWndExtra", ctypes.c_int),
        ("hInstance", wt.HINSTANCE),
        ("hIcon", wt.HICON),
        ("hCursor", wt.HANDLE),
        ("hbrBackground", wt.HBRUSH),
        ("lpszMenuName", wt.LPCWSTR),
        ("lpszClassName", wt.LPCWSTR),
    ]


user32.RegisterClassW.argtypes = [ctypes.POINTER(WNDCLASSW)]
user32.RegisterClassW.restype = wt.ATOM
user32.LoadCursorW.argtypes = [wt.HINSTANCE, wt.LPCWSTR]
user32.LoadCursorW.restype = wt.HANDLE
user32.PostQuitMessage.argtypes = [ctypes.c_int]

user32.DefWindowProcW.argtypes = [wt.HWND, wt.UINT, WPARAM, LPARAM]
user32.DefWindowProcW.restype = LRESULT
user32.CreateWindowExW.argtypes = [wt.DWORD, wt.LPCWSTR, wt.LPCWSTR, wt.DWORD,
                                   ctypes.c_int, ctypes.c_int, ctypes.c_int, ctypes.c_int,
                                   wt.HWND, wt.HMENU, wt.HINSTANCE, wt.LPVOID]
user32.CreateWindowExW.restype = wt.HWND
user32.SetWindowLongPtrW.argtypes = [wt.HWND, ctypes.c_int, ctypes.c_void_p]
user32.SetWindowLongPtrW.restype = ctypes.c_void_p
user32.GetMessageW.argtypes = [ctypes.POINTER(wt.MSG), wt.HWND, wt.UINT, wt.UINT]
user32.GetMessageW.restype = ctypes.c_int
user32.TranslateMessage.argtypes = [ctypes.POINTER(wt.MSG)]
user32.DispatchMessageW.argtypes = [ctypes.POINTER(wt.MSG)]
user32.DispatchMessageW.restype = LRESULT
user32.PostThreadMessageW.argtypes = [wt.DWORD, wt.UINT, WPARAM, LPARAM]
user32.ShowWindow.argtypes = [wt.HWND, ctypes.c_int]
user32.SetForegroundWindow.argtypes = [wt.HWND]
user32.GetWindowThreadProcessId.argtypes = [wt.HWND, ctypes.POINTER(wt.DWORD)]
user32.GetWindowThreadProcessId.restype = wt.DWORD
kernel32.GetCurrentThreadId.restype = wt.DWORD
kernel32.GetModuleHandleW.argtypes = [wt.LPCWSTR]
kernel32.GetModuleHandleW.restype = wt.HINSTANCE

GWLP_WNDPROC = -4
WM_DESTROY = 0x0002
WM_LBUTTONDOWN = 0x0201
BM_CLICK = 0x00F5
WS_OVERLAPPEDWINDOW = 0x00CF0000
WS_CHILD = 0x40000000
WS_VISIBLE = 0x10000000
BS_PUSHBUTTON = 0x00000000
ES_LEFT = 0x0000

_clicks = 0
_orig_btn_proc = None
_btn_proc_ref = None


def _btn_proc(hwnd, msg, wp, lp):
    global _clicks
    if msg in (WM_LBUTTONDOWN, BM_CLICK):
        _clicks += 1
    return user32.DefWindowProcW(hwnd, msg, wp, lp)


def _main_proc(hwnd, msg, wp, lp):
    if msg == WM_DESTROY:
        user32.PostQuitMessage(0)
        return 0
    return user32.DefWindowProcW(hwnd, msg, wp, lp)


_main_proc_ref = WNDPROC(_main_proc)


class TestWindow:
    def __init__(self):
        self.title = f"ahk-mcp-uia-test-{os.getpid()}"
        self.hwnd = None
        self.button = None
        self.button2 = None
        self.button3 = None
        self.edit = None
        self.thread_id = None
        self._ready = threading.Event()
        self._pump = threading.Thread(target=self._run, daemon=True)
        self._pump.start()
        if not self._ready.wait(timeout=5):
            raise RuntimeError("test window failed to create")
        time.sleep(0.3)

    def _run(self):
        # The window MUST be created and pumped on the same thread, otherwise
        # its owning thread never services UIA's WM_GETOBJECT and cross-process
        # ElementFromHandle blocks.
        self.thread_id = kernel32.GetCurrentThreadId()
        inst = kernel32.GetModuleHandleW(None)
        wc = WNDCLASSW()
        wc.lpfnWndProc = _main_proc_ref
        wc.hInstance = inst
        wc.lpszClassName = "AhkMcpUiaTestCls"
        wc.hCursor = user32.LoadCursorW(None, wt.LPCWSTR(32512))
        if not user32.RegisterClassW(ctypes.byref(wc)):
            self._ready.set()
            return
        self.hwnd = user32.CreateWindowExW(0, "AhkMcpUiaTestCls", self.title,
                                           WS_OVERLAPPEDWINDOW, 100, 100, 420, 300,
                                           None, None, inst, None)
        self.button = user32.CreateWindowExW(0, "BUTTON", "ClickMe",
                                             WS_CHILD | WS_VISIBLE | BS_PUSHBUTTON,
                                             20, 20, 160, 40, self.hwnd, None, inst, None)
        self.edit = user32.CreateWindowExW(0, "EDIT", "hello",
                                           WS_CHILD | WS_VISIBLE | ES_LEFT,
                                           20, 80, 200, 28, self.hwnd, None, inst, None)
        # Duplicate caption (exercises :N occurrence index) and a caption with
        # reserved characters (exercises percent-encoding round-trip).
        self.button2 = user32.CreateWindowExW(0, "BUTTON", "ClickMe",
                                              WS_CHILD | WS_VISIBLE | BS_PUSHBUTTON,
                                              20, 120, 160, 40, self.hwnd, None, inst, None)
        self.button3 = user32.CreateWindowExW(0, "BUTTON", 'A/B"C:D',
                                              WS_CHILD | WS_VISIBLE | BS_PUSHBUTTON,
                                              20, 170, 160, 40, self.hwnd, None, inst, None)
        global _btn_proc_ref, _orig_btn_proc
        _btn_proc_ref = WNDPROC(_btn_proc)
        _orig_btn_proc = user32.SetWindowLongPtrW(self.button, GWLP_WNDPROC,
                                                  ctypes.cast(_btn_proc_ref, ctypes.c_void_p))
        user32.ShowWindow(self.hwnd, 5)
        self._ready.set()
        msg = wt.MSG()
        while user32.GetMessageW(ctypes.byref(msg), None, 0, 0) > 0:
            user32.TranslateMessage(ctypes.byref(msg))
            user32.DispatchMessageW(ctypes.byref(msg))

    def close(self):
        if self.thread_id:
            user32.PostThreadMessageW(self.thread_id, 0x0012, 0, 0)  # WM_QUIT
        self._pump.join(timeout=3)


class HubClient:
    def __init__(self):
        env = os.environ.copy()
        env["AHK_MCP_CONFIG"] = self._empty_cfg()
        self.proc = subprocess.Popen([HUB], stdin=subprocess.PIPE, stdout=subprocess.PIPE,
                                     stderr=subprocess.PIPE, env=env)
        self.lines = queue.Queue()
        self.next_id = 1
        threading.Thread(target=self._read, daemon=True).start()

    @staticmethod
    def _empty_cfg():
        import tempfile
        fd, path = tempfile.mkstemp(prefix="ahk-uia-cfg-", suffix=".json")
        os.write(fd, b"{}")
        os.close(fd)
        return path

    def _read(self):
        for raw in self.proc.stdout:
            self.lines.put(raw.decode("utf-8", "replace").rstrip("\r\n"))

    def call(self, method, params=None, timeout=60):
        rid = self.next_id
        self.next_id += 1
        req = {"jsonrpc": "2.0", "id": rid, "method": method}
        if params is not None:
            req["params"] = params
        self.proc.stdin.write((json.dumps(req) + "\n").encode("utf-8"))
        self.proc.stdin.flush()
        return json.loads(self.lines.get(timeout=timeout))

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
            self.proc.wait(timeout=10)
        except subprocess.TimeoutExpired:
            self.proc.kill()


def main():
    failures = []

    def check(cond, label):
        print(("PASS" if cond else "FAIL") + ": " + label)
        if not cond:
            failures.append(label)

    win = TestWindow()
    hub = HubClient()
    try:
        init = hub.call("initialize", {"protocolVersion": "2025-03-26",
                                       "capabilities": {}, "clientInfo": {"name": "uia-gate", "version": "1"}})
        check("result" in init, "initialize")
        tl = hub.call("tools/list")
        names = [t["name"] for t in tl["result"]["tools"]]
        check(len(names) == 64, f"tools/list count == 64 (got {len(names)})")
        for t in ("uia_windows", "uia_tree", "uia_find", "uia_element", "uia_under_cursor", "uia_highlight"):
            check(t in names, f"tool present: {t}")

        wins = hub.tool("uia_windows", {"title_filter": "ahk-mcp-uia-test"})
        check(wins.get("ok") is True, "uia_windows ok")
        found = [w for w in wins.get("windows", []) if w["hwnd"] == int(win.hwnd)]
        check(len(found) == 1, "uia_windows finds our test window")

        tree = hub.tool("uia_tree", {"hwnd": int(win.hwnd), "depth": 3})
        check(tree.get("ok") is True, "uia_tree ok")
        lines = tree.get("lines", [])
        check(any('Button "ClickMe"' in l for l in lines), "uia_tree shows Button ClickMe")
        check(any("@Window" in l or l.startswith("Window") for l in lines), "uia_tree root is Window")

        find = hub.tool("uia_find", {"hwnd": int(win.hwnd), "query": "ClickMe"})
        check(find.get("ok") is True and len(find.get("matches", [])) >= 1, "uia_find finds ClickMe")
        path = find["matches"][0]["path"] if find.get("matches") else ""
        check(bool(path), "uia_find returns a durable path")

        el = hub.tool("uia_element", {"hwnd": int(win.hwnd), "path": path})
        check(el.get("ok") is True and el.get("name") == "ClickMe", "uia_element resolves path to ClickMe")
        pats = [p["pattern"] for p in el.get("patterns", [])]
        check("Invoke" in pats, "uia_element reports Invoke pattern availability")
        check(el.get("snippetValidated") is False, "snippet marked unvalidated (honest)")

        root = hub.tool("uia_element", {"hwnd": int(win.hwnd)})
        check(root.get("ok") is True and root.get("controlType") == "Window", "uia_element root is Window")

        # Path grammar edge cases: duplicate captions (:N) and reserved chars.
        dup = hub.tool("uia_find", {"hwnd": int(win.hwnd), "query": "ClickMe"})
        dpaths = [m["path"] for m in dup.get("matches", [])]
        check(len(dpaths) >= 2 and len(set(dpaths)) == len(dpaths),
              "duplicate captions yield distinct durable paths")
        for p in dpaths:
            el = hub.tool("uia_element", {"hwnd": int(win.hwnd), "path": p})
            check(el.get("ok") is True and el.get("name") == "ClickMe",
                  f"duplicate path resolves to ClickMe: {p}")
        sp = hub.tool("uia_find", {"hwnd": int(win.hwnd), "query": "A/B"})
        check(sp.get("ok") is True and len(sp.get("matches", [])) >= 1,
              "reserved-char caption found")
        if sp.get("matches"):
            spath = sp["matches"][0]["path"]
            check("%2F" in spath and "%22" in spath and "%3A" in spath,
                  "reserved chars percent-encoded in path")
            sel = hub.tool("uia_element", {"hwnd": int(win.hwnd), "path": spath})
            check(sel.get("ok") is True and sel.get("name") == 'A/B"C:D',
                  "reserved-char path round-trips to exact caption")

        uc = hub.tool("uia_under_cursor", {})
        check(uc.get("ok") is True, "uia_under_cursor ok")

        hl = hub.tool("uia_highlight", {"rect": {"x": 120, "y": 120, "w": 200, "h": 120}, "duration_ms": 400})
        check(hl.get("ok") is True, "uia_highlight ok")
        time.sleep(0.6)

        # Negative controls
        bad = hub.tool("uia_tree", {"hwnd": 99999999})
        check(bad.get("ok") is False, "negative: bogus hwnd rejected")
        noq = hub.tool("uia_find", {"hwnd": int(win.hwnd)})
        check(noq.get("ok") is False, "negative: uia_find without query rejected")
        badpath = hub.tool("uia_element", {"hwnd": int(win.hwnd), "path": 'Button"DoesNotExist"'})
        check(badpath.get("ok") is False, "negative: unresolved path rejected")

        # Read-only proof: the button was never clicked/invoked.
        check(_clicks == 0, f"read-only guarantee: button click count == 0 (got {_clicks})")
    finally:
        hub.close()
        win.close()

    print(f"\n{len(failures)} failure(s)")
    return 1 if failures else 0


if __name__ == "__main__":
    raise SystemExit(main())
