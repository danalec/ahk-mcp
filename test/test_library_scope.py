"""Gate 32: scope-aware library symbols via the sibling Rust ahk `symbols` tool.

Proves the library catalog uses the real parser AST (container/scope/static)
when the Rust bridge is configured, falling back to heuristic otherwise.
"""
import os
import sys
import tempfile

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
from test_protocol import HubClient, find_rust_ahk

LIB = '''#Requires AutoHotkey v2.0
GlobalFn() {
    NestedFn() {
        return 1
    }
    return NestedFn()
}
class MyClass {
    static StaticMethod() {
        return 2
    }
    Prop := 5
}
^F1::GlobalFn()
MyLabel:
s := "Fake() {"
'''


def main():
    failures = []

    def check(cond, label):
        print(("PASS" if cond else "FAIL") + ": " + label)
        if not cond:
            failures.append(label)

    rust = find_rust_ahk()
    if not rust:
        print("SKIP: sibling Rust ahk.exe not built")
        return 0

    root = tempfile.mkdtemp(prefix="ahk-scope-")
    with open(os.path.join(root, "lib.ahk"), "w", encoding="utf-8") as f:
        f.write(LIB)

    hub = HubClient(extra_args=["--rust-ahk", rust], env={"AHK_MCP_ALLOWED_DIRS": root})
    try:
        hub.call("initialize", {"protocolVersion": "2025-06-18", "capabilities": {},
                                "clientInfo": {"name": "scope-gate", "version": "1"}})
        info = hub.tool("library_info", {"name": "lib", "dirs": [root]}, timeout=90)
        lib = info.get("library", {})
        check(info.get("ok") is True, "library_info ok")
        check(lib.get("scopeAware") is True, "scope-aware mode active (Rust bridge)")
        syms = {s["name"]: s for s in lib.get("symbols", [])}
        check("GlobalFn" in syms and syms["GlobalFn"]["kind"] == "Function", "GlobalFn function")
        check("NestedFn" in syms and syms["NestedFn"].get("container") == "GlobalFn",
              "nested function carries container GlobalFn (scope-aware)")
        check("MyClass" in syms and syms["MyClass"]["kind"] == "Class", "MyClass class")
        sm = syms.get("StaticMethod", {})
        check(sm.get("kind") == "Method" and sm.get("container") == "MyClass",
              "StaticMethod is Method in MyClass (not heuristic Function)")
        check("Prop" in syms and syms["Prop"]["kind"] == "Property", "Prop property")
        check("Fake" not in syms, "string literal 'Fake() {' is not a symbol")
        check(any(s["kind"] == "Hotkey" for s in syms.values()), "hotkey detected")
        check("MyLabel" in syms and syms["MyLabel"]["kind"] == "Label", "label detected")
    finally:
        hub.close()

    print(f"\n{len(failures)} failure(s)")
    return 1 if failures else 0


if __name__ == "__main__":
    raise SystemExit(main())
