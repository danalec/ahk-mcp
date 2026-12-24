"""AutoItX automation bridge: launch a hosted AutoItX session (x64 + x86) and drive
the curated AU3_* exports over the named pipe against the real installed DLLs.

AutoItX is the DLL form of the AutoIt engine (automation API, no script loop). The
launcher hosts the DLL in-process and starts the agent in-process, which exposes the
AU3_* functions through exact WINAPI prototypes. Skips cleanly when AutoItX is not
installed. Clipboard (ClipGet/ClipPut) is intentionally not asserted here: the
hub-spawned host runs on an isolated window station where clipboard access is
blocked, so it is environment-dependent rather than a bridge property.
"""
import os
import sys
import time

HERE = os.path.dirname(os.path.abspath(__file__))
sys.path.insert(0, HERE)
from test_protocol import HubClient  # noqa: E402


def main():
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
        ver = c.tool("version")
        oracles = ver.get("oracles", {})
        if "autoitx" not in oracles and "autoitx-x86" not in oracles:
            print("SKIP  AutoItX not installed/discovered; nothing to prove")
            return 0

        for interp in ("autoitx", "autoitx-x86"):
            if interp not in oracles:
                continue
            tag = interp
            launch = c.tool("debug_launch", {"source": "", "interpreter": interp,
                                             "stop_on_entry": False, "headless": True})
            sid = launch.get("sessionId")
            check(f"debug_launch {tag} running", launch.get("ok") is True
                  and launch.get("state") == "running", repr(launch))
            if not sid:
                continue
            time.sleep(0.8)

            lst = c.tool("autoitx", {"session_id": sid})
            check(f"{tag} list functions", lst.get("ok") is True
                  and len(lst.get("functions", [])) >= 15, repr(lst.get("module")))

            pe = c.tool("autoitx", {"session_id": sid, "func": "ProcessExists",
                                    "args": ["explorer.exe"]})
            check(f"{tag} ProcessExists(explorer) > 0", pe.get("ok") is True
                  and isinstance(pe.get("result"), int) and pe.get("result") > 0, repr(pe))
            pn = c.tool("autoitx", {"session_id": sid, "func": "ProcessExists",
                                    "args": ["no_such_proc_xyz.exe"]})
            check(f"{tag} ProcessExists(absent) == 0", pn.get("ok") is True
                  and pn.get("result") == 0, repr(pn))

            we = c.tool("autoitx", {"session_id": sid, "func": "WinExists",
                                    "args": ["Program Manager", ""]})
            check(f"{tag} WinExists(Program Manager) == 1", we.get("ok") is True
                  and we.get("result") == 1, repr(we))
            wt = c.tool("autoitx", {"session_id": sid, "func": "WinGetTitle",
                                    "args": ["Program Manager", ""]})
            check(f"{tag} WinGetTitle out-string", wt.get("ok") is True
                  and wt.get("result") == "Program Manager", repr(wt))
            wp = c.tool("autoitx", {"session_id": sid, "func": "WinGetPos",
                                    "args": ["Program Manager", ""]})
            r = wp.get("result", {})
            check(f"{tag} WinGetPos out-RECT", wp.get("ok") is True
                  and isinstance(r, dict) and r.get("width", 0) > 0 and r.get("height", 0) > 0,
                  repr(wp))

            mg = c.tool("autoitx", {"session_id": sid, "func": "MouseGetPos", "args": []})
            mr = mg.get("result", {})
            check(f"{tag} MouseGetPos out-POINT", mg.get("ok") is True
                  and isinstance(mr, dict) and "x" in mr and "y" in mr, repr(mg))
            ia = c.tool("autoitx", {"session_id": sid, "func": "IsAdmin", "args": []})
            check(f"{tag} IsAdmin int return", ia.get("ok") is True
                  and isinstance(ia.get("result"), int), repr(ia))
            sl = c.tool("autoitx", {"session_id": sid, "func": "Sleep", "args": [30]})
            check(f"{tag} Sleep void", sl.get("ok") is True, repr(sl))

            # Negative control: an unknown function must be rejected, not silently ok.
            bad = c.tool("autoitx", {"session_id": sid, "func": "NoSuchFunc", "args": []})
            check(f"{tag} unknown function rejected", bad.get("ok") is False, repr(bad))
            # Negative control: missing required args must be rejected.
            short = c.tool("autoitx", {"session_id": sid, "func": "WinExists", "args": []})
            check(f"{tag} missing args rejected", short.get("ok") is False, repr(short))

            # Full expression eval (numeric + strings + '&' concat + common builtins)
            # when the build exposes the SHA-pinned term parser. Negative controls included.
            rt = c.tool("runtime_inspect", {"session_id": sid})
            if rt.get("evalReady"):
                for expr, want in [("2 + 3", "5"), ("2 + 3 * 4", "14"), ("(2+3)*4", "20"),
                                   ("1.5 + 2.25", "3.75"), ("10 / 4", "2.5"), ("-5 + 3", "-2"),
                                   ("((2+3)*(4-1))", "15"), ("100 - 20 / 5", "96"),
                                   ("-1.5", "-1.5"), (".5", "0.5"), ("0x10", "16"),
                                   ("2147483648", "2147483648"), ("2 * -1.5", "-3"),
                                   ('"abc" & "def"', "abcdef"), ('"a" & 1+2', "a3"),
                                   ('StringUpper("abc")', "ABC"), ('StringLower("ABC")', "abc"),
                                   ('StringLen("hello")', "5"), ('Abs(-5)', "5"),
                                   ('StringLeft("hello",2)', "he"), ('StringMid("hello",2,3)', "ell"),
                                   ('Mod(10,3)', "1"), ('BitAND(12,10)', "8"),
                                   ('StringReplace("aaa","a","b")', "bbb"), ('Chr(65)', "A"),
                                   ('Asc("A")', "65"), ('StringInStr("hello","ll")', "3"),
                                   ('StringReverse("abc")', "cba"), ('Sqrt(16)', "4"), ('Int(3.9)', "3"),
                                   ("StringFormat('%s=%d', 'x', 5)", "x=5"),
                                   ("StringFormat('%05.2f', 3.14159)", "03.14"),
                                   ("Hex(255)", "000000FF"), ("Hex(255, 4)", "00FF"),
                                   ("Hex(-1)", "FFFFFFFF"), ("Dec('FF')", "255"), ("Dec('10')", "16"),
                                   ("StringIsFloat('1.5')", "1"), ("StringIsXDigit('1aF')", "1"),
                                   ("StringIsASCII('abc')", "1"), ("IsNumber(12)", "1"),
                                   ("IsString('a')", "1"), ("IsInt(12)", "1"), ("IsInt(12.5)", "0"),
                                   ("IsFloat(12.5)", "1"),
                                   ("StringStripWS('  a b  ', 1)", "a b  "),
                                   ("StringStripWS('  a b  ', 3)", "a b"),
                                   ("StringStripWS('a   b', 4)", "a b"),
                                   ("StringStripWS('a   b', 8)", "ab"),
                                   ("StringStripCR('a' & @CR & 'b')", "ab"),
                                   ("StringInStr('Hello', 'hello')", "1"),
                                   ("StringInStr('Hello', 'hello', 1)", "0"),
                                   ("StringLen(StringAddCR('a' & @LF & 'b'))", "4")]:
                    ev = c.tool("eval", {"session_id": sid, "expr": expr})
                    check(f"{tag} eval {expr} == {want}",
                          ev.get("ok") is True and str(ev.get("result")) == want, repr(ev))
                dz = c.tool("eval", {"session_id": sid, "expr": "7 / 0"})
                check(f"{tag} eval division-by-zero rejected", dz.get("ok") is False, repr(dz))
                bad = c.tool("eval", {"session_id": sid, "expr": "2 +"})
                check(f"{tag} eval malformed rejected", bad.get("ok") is False, repr(bad))
                var = c.tool("eval", {"session_id": sid, "expr": "$gx"})
                check(f"{tag} eval undefined variable rejected", var.get("ok") is False, repr(var))
                evl = c.tool("eval", {"session_id": sid, "expr": "Eval('gx')"})
                check(f"{tag} eval Eval() undefined variable rejected", evl.get("ok") is False, repr(evl))
                nob = c.tool("eval", {"session_id": sid, "expr": "NoSuchFunc(1)"})
                check(f"{tag} eval unknown builtin rejected", nob.get("ok") is False, repr(nob))
                # Full AutoIt script eval fallback (one-shot AutoIt3 Execute): variables
                # seeded through `vars`, AutoIt-only builtins (StringSplit/UBound), Eval().
                fb1 = c.tool("eval", {"session_id": sid, "expr": "$gx", "vars": {"gx": 7}})
                check(f"{tag} eval $gx via autoit fallback == 7",
                      fb1.get("ok") is True and str(fb1.get("result")) == "7", repr(fb1))
                fb2 = c.tool("eval", {"session_id": sid, "expr": "$gx + 1", "vars": {"gx": 7}})
                check(f"{tag} eval $gx + 1 via autoit fallback == 8",
                      fb2.get("ok") is True and str(fb2.get("result")) == "8", repr(fb2))
                fb3 = c.tool("eval", {"session_id": sid, "expr": "Eval('gx')", "vars": {"gx": 7}})
                check(f"{tag} eval Eval('gx') via autoit fallback == 7",
                      fb3.get("ok") is True and str(fb3.get("result")) == "7", repr(fb3))
                fb4 = c.tool("eval", {"session_id": sid, "expr": "UBound(StringSplit('a,b,c', ','))"})
                check(f"{tag} eval UBound(StringSplit) via autoit fallback == 4",
                      fb4.get("ok") is True and str(fb4.get("result")) == "4", repr(fb4))

            term = c.tool("debug_terminate", {"session_id": sid})
            check(f"{tag} debug_terminate", term.get("ok") is True, repr(term))
    finally:
        c.close()

    print(f"\nAutoItX module: {'PASS' if failures == 0 else 'FAIL'} ({failures} failures)")
    return 1 if failures else 0


if __name__ == "__main__":
    sys.exit(main())
