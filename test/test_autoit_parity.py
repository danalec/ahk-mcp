"""Gate 36: Differential parity between official AutoIt v3 (`autoit`) and Rust `ahk` (`rust-au3`).

Runs `probe_matrix` (`mode="check"` and `mode="run"`) and `diff_trace` side by side
against the installed `AutoIt3_x64.exe` and sibling Rust `ahk.exe` (`--dialect=au3`).
Skips cleanly when either backend is unavailable.
"""
import os
import sys

HERE = os.path.dirname(os.path.abspath(__file__))
sys.path.insert(0, HERE)
from test_protocol import HubClient  # noqa: E402


CHECK_CASES = [
    {"name": "valid_expr", "source": 'Local $x = 20 + 22\nConsoleWrite($x)\n'},
    {"name": "valid_func_loop", "source": (
        'Func Add($a, $b)\n'
        '    Return $a + $b\n'
        'EndFunc\n'
        'Local $s = 0\n'
        'For $i = 1 To 5\n'
        '    $s = Add($s, $i)\n'
        'Next\n'
        'ConsoleWrite($s)\n'
    )},
    {"name": "invalid_missing_rhs", "source": 'Local $x =\nConsoleWrite("never")\n'},
    {"name": "invalid_unclosed_if", "source": 'If 1 = 1 Then\n    ConsoleWrite("no endif")\n'},
]

RUN_CASES = [
    {"name": "arith_precedence", "source": 'ConsoleWrite((2 + 3) * 4 - 10 / 2)\n'},
    {"name": "string_builtins", "source": (
        'Local $s = StringUpper("he") & StringLower("LLO")\n'
        'ConsoleWrite($s & ":" & StringLen($s) & ":" & StringMid($s, 2, 3))\n'
    )},
    {"name": "for_while_sum", "source": (
        'Local $s = 0\n'
        'For $i = 1 To 6\n'
        '    $s += $i\n'
        'Next\n'
        'Local $j = 0\n'
        'While $j < 3\n'
        '    $j += 1\n'
        '    $s += $j\n'
        'WEnd\n'
        'ConsoleWrite($s)\n'
    )},
    {"name": "select_switch", "source": (
        'Local $v = 2\n'
        'Local $out = ""\n'
        'Switch $v\n'
        '    Case 1\n'
        '        $out = "one"\n'
        '    Case 2\n'
        '        $out = "two"\n'
        '    Case Else\n'
        '        $out = "other"\n'
        'EndSwitch\n'
        'Select\n'
        '    Case $v > 5\n'
        '        $out &= ":gt5"\n'
        '    Case $v = 2\n'
        '        $out &= ":eq2"\n'
        'EndSelect\n'
        'ConsoleWrite($out)\n'
    )},
    {"name": "func_recursion_and_byref", "source": (
        'Func Bump(ByRef $n, $d)\n'
        '    $n += $d\n'
        'EndFunc\n'
        'Func Fact($k)\n'
        '    If $k <= 1 Then Return 1\n'
        '    Return $k * Fact($k - 1)\n'
        'EndFunc\n'
        'Local $x = 10\n'
        'Bump($x, 5)\n'
        'ConsoleWrite($x & ":" & Fact(5))\n'
    )},
    {"name": "arrays_and_stringsplit", "source": (
        'Local $parts = StringSplit("a,b,c", ",")\n'
        'ConsoleWrite($parts[0] & ":" & $parts[1] & ":" & $parts[3] & ":" & UBound($parts))\n'
    )},
    {"name": "math_and_bitops", "source": (
        'ConsoleWrite(Mod(17, 5) & ":" & BitAND(12, 10) & ":" & BitOR(12, 10) & ":" & Int(3.9) & ":" & Hex(255, 2) & ":" & Dec("1A"))\n'
    )},
    {"name": "string_replace_strip", "source": (
        'ConsoleWrite(StringReplace("aa-bb-aa", "aa", "X") & ":" & StringStripWS("  hi  there  ", 7))\n'
    )},
    {"name": "do_until_loop", "source": (
        'Local $n = 1\n'
        'Do\n'
        '    $n *= 2\n'
        'Until $n >= 16\n'
        'ConsoleWrite($n)\n'
    )},
]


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
        if "autoit" not in oracles:
            print("SKIP  autoit oracle not discovered")
            return 0
        rust_info = ver.get("rustAhk", {})
        if not rust_info.get("available"):
            print("SKIP  rust ahk binary not available")
            return 0
        srf = c.tool("rust_ahk_surface", {"dialect": "au3"})
        if srf.get("dialect") != "au3":
            print(f"SKIP  rust ahk does not expose au3 dialect: {srf!r}")
            return 0

        check("autoit and rust-au3 backends available",
              "autoit" in oracles and srf.get("total", 0) > 0,
              repr((oracles.get("autoit"), srf)))

        pm_chk = c.tool("probe_matrix", {
            "mode": "check",
            "interpreters": ["autoit", "rust-au3"],
            "cases": CHECK_CASES,
        })
        check("probe_matrix check parity [autoit vs rust-au3]",
              pm_chk.get("ok") is True
              and pm_chk.get("totalCases") == len(CHECK_CASES)
              and pm_chk.get("divergedCases") == 0,
              repr(pm_chk))

        pm_run = c.tool("probe_matrix", {
            "mode": "run",
            "interpreters": ["autoit", "rust-au3"],
            "cases": RUN_CASES,
        })
        check("probe_matrix run parity [autoit vs rust-au3]",
              pm_run.get("ok") is True
              and pm_run.get("totalCases") == len(RUN_CASES)
              and pm_run.get("divergedCases") == 0,
              repr([r for r in pm_run.get("results", []) if r.get("diverged")]))

        # Spot-check diff_trace output normalization across both engines.
        dt_eq = c.tool("diff_trace", {
            "source": (
                'Local $s = 0\n'
                'For $i = 1 To 4\n'
                '    $s += $i\n'
                'Next\n'
                'ConsoleWrite("sum=" & $s)\n'
            ),
            "interp_a": "autoit",
            "interp_b": "rust-au3",
        })
        check("diff_trace equivalent output and outcome [autoit vs rust-au3]",
              dt_eq.get("ok") is True
              and dt_eq.get("equivalentOutput") is True
              and dt_eq.get("equivalentOutcome") is True
              and dt_eq.get("sideA", {}).get("output") == "sum=10"
              and dt_eq.get("sideB", {}).get("output") == "sum=10"
              and dt_eq.get("divergence", {}).get("diverged") is False,
              repr(dt_eq))

        # Check negative divergence reporting when output differs by interpreter.
        dt_err = c.tool("diff_trace", {
            "source": 'ConsoleWrite("len=" & StringLen("abcd"))\n',
            "interp_a": "autoit",
            "interp_b": "rust-au3",
        })
        check("diff_trace single-line builtin parity [autoit vs rust-au3]",
              dt_err.get("ok") is True
              and dt_err.get("equivalentOutput") is True
              and dt_err.get("sideA", {}).get("output") == "len=4"
              and dt_err.get("sideB", {}).get("output") == "len=4",
              repr(dt_err))
    finally:
        c.close()

    print(f"AutoIt parity summary: {failures} failure(s)")
    return 1 if failures else 0


if __name__ == "__main__":
    sys.exit(main())
