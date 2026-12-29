"""Gate 26: AutoHotkey library catalog (library_list/info/search/import).

Uses temporary synthetic libraries (deterministic, no network). import is
preview-by-default; the negative control proves preview does not write, and
apply refuses silent overwrite.
"""
import os
import sys
import tempfile

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
from test_uia import HubClient

LIB_A = '''; Library A for testing
#Include other.ahk
Foo(x) {
    return x
}
class Bar {
    Baz() {
        return 1
    }
}
^F1::Foo(1)
'''
LIB_B = '''; Library B
Helper() {
    return 2
}
'''


def main():
    failures = []

    def check(cond, label):
        print(("PASS" if cond else "FAIL") + ": " + label)
        if not cond:
            failures.append(label)

    libdir = tempfile.mkdtemp(prefix="ahk-lib-")
    target = tempfile.mkdtemp(prefix="ahk-lib-target-")
    with open(os.path.join(libdir, "libA.ahk"), "w", encoding="utf-8") as f:
        f.write(LIB_A)
    with open(os.path.join(libdir, "libB.ahk"), "w", encoding="utf-8") as f:
        f.write(LIB_B)

    hub = HubClient()
    try:
        hub.call("initialize", {"protocolVersion": "2025-06-18", "capabilities": {},
                                "clientInfo": {"name": "lib-gate", "version": "1"}})
        names = [t["name"] for t in hub.call("tools/list")["result"]["tools"]]
        for t in ("library_list", "library_info", "library_search", "library_import"):
            check(t in names, f"tool present: {t}")

        lst = hub.tool("library_list", {"dirs": [libdir]})
        check(lst.get("ok") is True and lst.get("count") == 2, "library_list finds 2 libraries")
        la = next((x for x in lst["libraries"] if x["name"] == "libA"), None)
        check(la is not None and "Bar" in la["classes"], "library_list reports classes")
        check(la is not None and "other.ahk" in la["includes"], "library_list reports #Include deps")
        filt = hub.tool("library_list", {"dirs": [libdir], "query": "libB"})
        check(filt.get("count") == 2 and len(filt["libraries"]) == 1 and
              filt["libraries"][0]["name"] == "libB", "library_list query filter")

        info = hub.tool("library_info", {"name": "libA", "dirs": [libdir]})
        syms = {s["name"]: s for s in info.get("library", {}).get("symbols", [])}
        check("Foo" in syms and syms["Foo"]["kind"] == "Function", "library_info Foo Function")
        check("Bar" in syms and syms["Bar"]["kind"] == "Class", "library_info Bar Class")
        check("Baz" in syms and syms["Baz"]["kind"] == "Method" and syms["Baz"]["container"] == "Bar",
              "library_info Baz Method in Bar")
        check(any(s["kind"] == "Hotkey" for s in syms.values()), "library_info detects hotkey")

        srch = hub.tool("library_search", {"query": "Foo", "dirs": [libdir]})
        check(any(m["symbol"] == "Foo" and m["library"] == "libA" for m in srch.get("matches", [])),
              "library_search finds Foo")
        srch2 = hub.tool("library_search", {"query": "Baz", "dirs": [libdir]})
        check(any(m["symbol"] == "Baz" and m["kind"] == "Method" for m in srch2.get("matches", [])),
              "library_search finds Method Baz")

        # import preview must NOT write
        imp = hub.tool("library_import", {"name": "libA", "target_dir": target, "dirs": [libdir]})
        check(imp.get("ok") is True and imp.get("applied") is False, "import preview applied:false")
        check(not os.path.exists(os.path.join(target, "libA.ahk")), "negative: preview did not write")
        check("attribution" in imp, "import preview carries attribution")

        # apply writes with attribution
        imp2 = hub.tool("library_import", {"name": "libA", "target_dir": target, "dirs": [libdir], "apply": True})
        dest = os.path.join(target, "libA.ahk")
        check(imp2.get("applied") is True and os.path.exists(dest), "import apply writes file")
        with open(dest, encoding="utf-8") as f:
            content = f.read()
        check("Imported by ahk-mcp" in content and "Foo(x)" in content, "imported file has attribution + source")

        # refuse silent overwrite
        imp3 = hub.tool("library_import", {"name": "libA", "target_dir": target, "dirs": [libdir], "apply": True})
        check(imp3.get("ok") is False, "negative: overwrite refused without overwrite:true")
        imp4 = hub.tool("library_import", {"name": "libA", "target_dir": target, "dirs": [libdir],
                                           "apply": True, "overwrite": True})
        check(imp4.get("applied") is True, "import overwrite:true succeeds")

        # negatives
        check(hub.tool("library_info", {"name": "nope", "dirs": [libdir]}).get("ok") is False,
              "negative: unknown library info errors")
        check(hub.tool("library_search", {"dirs": [libdir]}).get("ok") is False,
              "negative: library_search without query errors")
        check(hub.tool("library_import", {"name": "libA", "dirs": [libdir]}).get("ok") is False,
              "negative: import without target_dir errors")
    finally:
        hub.close()

    print(f"\n{len(failures)} failure(s)")
    return 1 if failures else 0


if __name__ == "__main__":
    raise SystemExit(main())
