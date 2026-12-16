"""Gate 1 desktop isolation & IAT dialog shield tests (warnings, runtime errors, throws, hangs, crashes)."""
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

        # 1. Warning in MsgBox mode -> captured cleanly, 0 desktop leaks, finishes quickly
        warn_v2 = '#NoTrayIcon\n#Warn VarUnset, MsgBox\ng() {\n    return lang("x")\n}\ng()\n'
        for name in ["v2.1", "v2.1-x86", "h-v2"]:
            if name not in oracles:
                continue
            t0 = time.time()
            r = c.tool("run", {"source": warn_v2, "interpreter": name})
            dt = time.time() - t0
            check(f"warn MsgBox [{name}]",
                  r.get("ok") is True and not r.get("hung")
                  and r.get("desktopLeaks") == 0 and dt < 5.0
                  and (len(r.get("warnings", [])) >= 1 or len(r.get("dialogs", [])) >= 1),
                  f"dt={dt:.2f}s res={r!r}")

        # 2. Runtime error (divide by zero) & unhandled Throw -> text, 0 desktop leaks
        for name in ["v2.1", "v2.1-x86", "h-v2"]:
            if name not in oracles:
                continue
            r1 = c.tool("run", {"source": "#NoTrayIcon\nx := 1 / 0\n", "interpreter": name})
            check(f"runtime error [{name}]",
                  r1.get("ok") is True and not r1.get("hung") and r1.get("desktopLeaks") == 0
                  and any("Zero" in e or "zero" in e or "Divide" in e for e in r1.get("errors", [])),
                  repr(r1))

            r2 = c.tool("run", {"source": '#NoTrayIcon\nThrow Error("boom")\n', "interpreter": name})
            check(f"unhandled throw [{name}]",
                  r2.get("ok") is True and not r2.get("hung") and r2.get("desktopLeaks") == 0
                  and any("boom" in e for e in r2.get("errors", [])),
                  repr(r2))

        # 3. Script MsgBox in headless mode -> suppressed by IAT shield, 0 desktop leaks, fast exit
        for name in ["v2.1", "v1"]:
            if name not in oracles:
                continue
            src = '#NoTrayIcon\nMsgBox, hello\nFileAppend, after, *\n' if name == "v1" else '#NoTrayIcon\nMsgBox("hello")\nFileAppend("after", "*")\n'
            t0 = time.time()
            r = c.tool("run", {"source": src, "interpreter": name, "timeout_ms": 5000})
            dt = time.time() - t0
            check(f"headless MsgBox suppressed [{name}]",
                  r.get("ok") is True and not r.get("hung") and r.get("output") == "after"
                  and r.get("desktopLeaks") == 0 and dt < 4.0,
                  f"dt={dt:.2f}s res={r!r}")

        # 4. Hung run cut cleanly by Job Object at custom timeout_ms
        t0 = time.time()
        hung = c.tool("run", {"source": '#NoTrayIcon\nFileAppend("started", "*")\nLoop\n    Sleep(50)\n',
                              "interpreter": "v2.1", "timeout_ms": 600})
        dt = time.time() - t0
        check("hung script terminated by job",
              hung.get("ok") is True and hung.get("hung") is True and hung.get("desktopLeaks") == 0 and dt < 4.0,
              f"dt={dt:.2f}s res={hung!r}")

        # 5. Fault exit code (0xC0000005) & real H-v2 load AV if reproducer present -> died=True, 0 desktop leaks
        crash = c.tool("run", {"source": "#NoTrayIcon\nExitApp(0xC0000005)\n", "interpreter": "v2.1", "timeout_ms": 5000})
        check("fault exit (0xC0000005) reported",
              crash.get("ok") is True and crash.get("died") is True
              and crash.get("faultCode") == "0xC0000005" and crash.get("desktopLeaks") == 0,
              repr(crash))
    finally:
        c.close()

    print(f"Isolation summary: {failures} failure(s)")
    return 1 if failures else 0


if __name__ == "__main__":
    sys.exit(main())
