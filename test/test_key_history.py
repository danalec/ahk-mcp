"""Gate 16 tests: key_history primary debugger feature + KeyManager framework."""
import json
import os
import sys
import tempfile
import time

HERE = os.path.dirname(os.path.abspath(__file__))
ROOT = os.path.dirname(HERE)
PROJ = os.path.dirname(ROOT)
sys.path.insert(0, HERE)
from test_protocol import HubClient  # noqa: E402


def find_rust_ahk():
    p = os.path.join(PROJ, "ahk", "target", "release", "ahk.exe")
    return p if os.path.isfile(p) else ""


def main():
    failures = 0

    def check(name, cond, detail=""):
        nonlocal failures
        if cond:
            print(f"PASS  {name}")
        else:
            failures += 1
            print(f"FAIL  {name}: {detail}")

    rust_exe = find_rust_ahk()
    cli = ["--rust-ahk", rust_exe] if rust_exe else []
    c = HubClient(cli)
    try:
        # 1. One-shot `run` with `key_history=True` + `block_hooks=True` captures synthetic SendInput events.
        oneshot_src = (
            "#NoTrayIcon\n"
            "SendInput('{a down}{a up}')\n"
            "Sleep(30)\n"
        )
        res_run = c.tool("run", {
            "source": oneshot_src,
            "interpreter": "v2.1",
            "headless": False,
            "block_hooks": True,
            "key_history": True,
            "timeout_ms": 8000,
        })
        kh_run = res_run.get("keyHistory") or {}
        run_events = kh_run.get("events") or []
        check("one-shot run with key_history=True captures synthetic events",
              res_run.get("ok") is True and kh_run.get("ok") is True
              and kh_run.get("blockHooks") is True
              and len(run_events) >= 2
              and any(e.get("source") in ("sendinput", "keybd_event") and e.get("key") == "A"
                      and e.get("kind") in ("synthetic_send", "key_up") for e in run_events),
              repr(res_run))

        # 2. Live DBGp session with `block_hooks=True` (WH_KEYBOARD_LL + RegisterHotKey virtualized).
        live_src = (
            "Persistent()\n"
            "InstallKeybdHook()\n"
            "hit_count := 0\n"
            "hit_last := ''\n"
            "Hotkey('^+k', OnCombo)\n"
            "OnCombo(hk) {\n"
            "    global hit_count, hit_last\n"
            "    hit_count += 1\n"
            "    hit_last := hk\n"
            "}\n"
            "ready := 1\n"
            "Sleep(150)\n"
            "loop {\n"
            "    Sleep(40)\n"
            "}\n"
        )
        dl = c.tool("debug_launch", {
            "source": live_src,
            "interpreter": "v2.1",
            "stop_on_entry": False,
            "headless": False,
            "suppress_dialogs": True,
            "render_gui": False,
            "block_hooks": True,
        })
        sid = dl.get("sessionId", "")
        check("debug_launch(block_hooks=True) succeeds",
              dl.get("ok") is True and bool(sid) and dl.get("blockHooks") is True,
              repr(dl))

        # Wait a beat for auto-execute section to register InstallKeybdHook + Hotkey('^+k').
        hk_res = {}
        hooks_res = {}
        for _ in range(25):
            hk_res = c.tool("key_history", {"session_id": sid, "action": "hotkeys"})
            hooks_res = c.tool("key_history", {"session_id": sid, "action": "hooks"})
            if hk_res.get("hotkeys") and hooks_res.get("hooks"):
                break
            time.sleep(0.1)

        check("live hotkeys list shows registered ^+K hotkey",
              hk_res.get("ok") is True
              and any(h.get("combo") == "^+K" and h.get("active") is True
                      for h in hk_res.get("hotkeys", [])),
              repr(hk_res))

        check("live hooks list shows virtualized WH_KEYBOARD_LL hook",
              hooks_res.get("ok") is True and hooks_res.get("blockHooks") is True
              and any(h.get("hookType") == "WH_KEYBOARD_LL" and h.get("blocked") is True
                      for h in hooks_res.get("hooks", [])),
              repr(hooks_res))

        # 3. Deterministically inject WM_HOTKEY and KBDLLHOOKSTRUCT (no OS keyboard hijacking).
        inj_hk = c.tool("key_history", {
            "session_id": sid,
            "action": "inject",
            "key": "^+k",
            "source": "hotkey",
            "event": "press",
        })
        inj_ll = c.tool("key_history", {
            "session_id": sid,
            "action": "inject",
            "key": "a",
            "source": "ll_hook",
            "event": "down",
        })
        check("key_history(inject) dispatches WM_HOTKEY and KBDLLHOOKSTRUCT",
              inj_hk.get("ok") is True and inj_hk.get("method") == "wm_hotkey" and int(inj_hk.get("seq", 0)) >= 1
              and inj_ll.get("ok") is True and inj_ll.get("method") == "wh_keyboard_ll" and int(inj_ll.get("seq", 0)) >= 1,
              f"hk={inj_hk} ll={inj_ll}")

        # Let message pump deliver WM_HOTKEY & read back scalar globals `hit_count` / `hit_last`.
        time.sleep(0.15)
        c.tool("debug_pause", {"session_id": sid})
        vars_res = c.tool("vars_get", {"session_id": sid})
        var_map = {v.get("name"): v.get("value") for v in vars_res.get("variables", [])}
        ev_cnt = c.tool("eval", {"session_id": sid, "expr": "hit_count"})
        ev_last = c.tool("eval", {"session_id": sid, "expr": "hit_last"})
        hit_cnt_ok = (str(var_map.get("hit_count", "")) == "1"
                      or (ev_cnt.get("ok") is True and str(ev_cnt.get("value", "")) == "1"))
        hit_last_ok = ("^+k" in str(var_map.get("hit_last", ""))
                       or (ev_last.get("ok") is True and "^+k" in str(ev_last.get("value", ""))))
        check("injected WM_HOTKEY invoked AHK callback OnCombo",
              hit_cnt_ok and hit_last_ok,
              f"cnt={ev_cnt} last={ev_last} vars={var_map}")

        # 4. Read key_history events + runtime_inspect(aspect="hotkeys"/"key_history").
        read_res = c.tool("key_history", {"session_id": sid, "action": "read", "max_events": 50})
        ev_list = read_res.get("events", [])
        check("key_history(read) returns injected + blocked hook/hotkey events",
              read_res.get("ok") is True
              and any(e.get("kind") == "debugger_inject" and e.get("injected") is True for e in ev_list)
              and any(e.get("kind") == "hook_install" and e.get("blocked") is True for e in ev_list),
              repr(read_res))

        ri_hk = c.tool("runtime_inspect", {"session_id": sid, "aspect": "hotkeys"})
        ri_kh = c.tool("runtime_inspect", {"session_id": sid, "aspect": "key_history"})
        check("runtime_inspect integrates hotkeys, hooks, conflicts, and keyHistory",
              ri_hk.get("ok") is True and isinstance(ri_hk.get("hotkeys"), list)
              and isinstance(ri_hk.get("hooks"), list)
              and isinstance(ri_hk.get("hotkeyConflicts"), list)
              and ri_kh.get("ok") is True and isinstance(ri_kh.get("keyHistory"), list)
              and len(ri_kh["keyHistory"]) >= 2,
              f"ri_hk={ri_hk} ri_kh={ri_kh}")

        # 3b. Resume briefly (AHK v2.1 auto-unhooks WH_KEYBOARD_LL while paused in DBGp),
        # then test explicit source='ll_hook' bypasses matching ^+K hotkey and targets hook path cleanly.
        c.tool("debug_continue", {"session_id": sid})
        for _ in range(25):
            hk_chk = c.tool("key_history", {"session_id": sid, "action": "hooks"})
            if hk_chk.get("keyboardHookCallback") is True:
                break
            time.sleep(0.05)

        inj_ll_hk = c.tool("key_history", {
            "session_id": sid,
            "action": "inject",
            "key": "^+K",
            "source": "ll_hook",
            "event": "down",
        })
        check("key_history(inject, source='ll_hook') targets hook path cleanly",
              inj_ll_hk.get("ok") is True and inj_ll_hk.get("method") == "wh_keyboard_ll"
              and int(inj_ll_hk.get("seq", 0)) >= 1,
              repr(inj_ll_hk))

        c.tool("debug_pause", {"session_id": sid})

        # 5. Live toggle_hooks (paused DBGp safepoint path!) & reclaim_hooks & clear.
        tog_on = c.tool("key_history", {"session_id": sid, "action": "toggle_hooks", "enabled": True, "reclaim": True})
        tog_off = c.tool("key_history", {"session_id": sid, "action": "toggle_hooks", "enabled": False})
        hooks_off = c.tool("key_history", {"session_id": sid, "action": "hooks"})
        rec = c.tool("key_history", {"session_id": sid, "action": "reclaim_hooks"})
        clr = c.tool("key_history", {"session_id": sid, "action": "clear"})
        after_clr = c.tool("key_history", {"session_id": sid, "action": "read"})
        check("toggle_hooks disables/enables hooks even when paused in DBGp, reclaim & clear work",
              tog_on.get("ok") is True and tog_on.get("blockHooks") is False and tog_on.get("hotkeysChanged", 0) >= 1
              and tog_off.get("ok") is True and tog_off.get("blockHooks") is True and tog_off.get("hotkeysChanged", 0) >= 1
              and hooks_off.get("ok") is True and hooks_off.get("blockHooks") is True
              and rec.get("ok") is True and rec.get("reclaimed") is True
              and clr.get("ok") is True and len(after_clr.get("events", [])) == 0,
              f"on={tog_on} off={tog_off} hooks_off={hooks_off} rec={rec} after={after_clr}")

        c.tool("debug_terminate", {"session_id": sid})

        # 6. Static & cross-script hotkey conflict analyzer (including remaps and brace-in-string).
        conflict_src = (
            "^a::MsgBox('first')\n"
            "^a::MsgBox('dup')\n"
            "*a::MsgBox('wildcard')\n"
            "$^a::MsgBox('hook_dup')\n"
            "#^l::MsgBox('win_lock_overlap')\n"
            "^z::MsgBox('{')\n"
            "a::b\n"
            "^x::return\n"
            "^x::return\n"
        )
        conf_res = c.tool("key_history", {"action": "conflicts", "source": conflict_src})
        ctypes = {item.get("type") for item in conf_res.get("conflicts", [])}
        combos = {item.get("combo") for item in conf_res.get("conflicts", [])}
        check("static conflict analyzer detects duplicate, wildcard_shadow, hook_vs_reg, os_hotkey_conflict & handles remap/brace-in-string",
              conf_res.get("ok") is True
              and {"duplicate", "wildcard_shadow", "hook_vs_reg", "os_hotkey_conflict"}.issubset(ctypes)
              and "^x" in combos,
              repr(conf_res))

        with tempfile.TemporaryDirectory(prefix="ahk-kh-") as td:
            f1 = os.path.join(td, "script_a.ahk")
            f2 = os.path.join(td, "script_b.ahk")
            with open(f1, "w", encoding="utf-8") as fh:
                fh.write("^+b::return\n")
            with open(f2, "w", encoding="utf-8") as fh:
                fh.write("^+b::return\n")
            cross = c.tool("key_history", {"action": "conflicts", "files": [f1, f2]})
            check("cross-script conflict analyzer flags global_overlap across files",
                  cross.get("ok") is True
                  and any(item.get("type") == "global_overlap" for item in cross.get("conflicts", [])),
                  repr(cross))

        # 7. Modular KeyManager framework check + runtime test under v2.1 and rust-v2.1.
        km_path = os.path.join(ROOT, "tools", "ahk", "KeyManager.ahk")
        km_demo = os.path.join(ROOT, "tools", "ahk", "KeyManagerDemo.ahk")
        check("KeyManager.ahk and KeyManagerDemo.ahk pass static check on v2.1",
              c.tool("check", {"file": km_path, "interpreter": "v2.1"}).get("ok") is True
              and c.tool("check", {"file": km_demo, "interpreter": "v2.1"}).get("ok") is True)

        km_unit_src = (
            f"#Include {km_path}\n"
            "km := KeyManager('nav', 'warn', false)\n"
            "km.DefineLayer('edit')\n"
            "cb := (*) => 1\n"
            "km.Bind('^+A', cb, 'nav')\n"
            "km.Bind('^+a', cb, 'nav')\n"  # duplicate in same layer
            "km.Bind('!+a', cb, 'global')\n"
            "km.Bind('*a', cb, 'nav')\n"   # wildcard shadow
            "n_lctrl := KeyManager.NormalizeKey('<^a')['normalized']\n"
            "n_plus := KeyManager.NormalizeKey('Ctrl++')['normalized']\n"
            "km.SetLayer('edit')\n"
            "nxt := km.CycleLayer(['nav', 'edit'])\n"
            "km.SetHookEnabled(false)\n"
            "km.ReclaimHookPriority()\n"
            "FileAppend(km.ExportStateJson() . '|norm=' . n_lctrl . ',' . n_plus, '*')\n"
        )
        km_van = c.tool("run", {"source": km_unit_src, "interpreter": "v2.1", "headless": True})
        km_raw_out = km_van.get("output", "")
        km_json_part, _, km_norm_part = km_raw_out.partition("|norm=")
        km_json = json.loads(km_json_part or "{}")
        check("KeyManager unit behavior & NormalizeKey (<^a, Ctrl++) work on vanilla v2.1",
              km_van.get("ok") is True
              and km_json.get("activeLayer") == "nav"
              and km_json.get("reclaimCount") == 1
              and km_json.get("conflictCount", 0) >= 2
              and km_norm_part == "<^a,^+",
              repr(km_van))

        # Also test KeyManager with OS Hotkey/Hook calls (including Disable + Unbind!) under block_hooks=True on vanilla v2.1.
        km_os_src = (
            f"#Include {km_path}\n"
            "km := KeyManager('default', 'warn', true)\n"
            "km.Bind('^!h', (*) => 1, 'global')\n"
            "km.Bind('$^+j', (*) => 1, 'default')\n"
            "dis_cnt := km.Disable('$^+j', 'default')\n"
            "unb_cnt := km.Unbind('$^+j', 'default')\n"
            "km.SetHookEnabled(false)\n"
            "km.SetHookEnabled(true, true)\n"
            "FileAppend(km.ExportStateJson() . '|du=' . dis_cnt . ',' . unb_cnt, '*')\n"
            "ExitApp()\n"
        )
        km_os_res = c.tool("run", {
            "source": km_os_src,
            "interpreter": "v2.1",
            "headless": False,
            "block_hooks": True,
            "key_history": True,
            "timeout_ms": 8000,
        })
        km_os_raw = km_os_res.get("output", "")
        km_os_json_part, _, km_os_du = km_os_raw.partition("|du=")
        km_os_json = json.loads(km_os_json_part or "{}")
        check("KeyManager live OS Disable/Unbind & hook toggles work cleanly under block_hooks=True",
              km_os_res.get("ok") is True and km_os_json.get("hookEnabled") is True
              and km_os_json.get("reclaimCount") == 1
              and km_os_json.get("bindingCount") == 1
              and km_os_du == "1,1"
              and len((km_os_res.get("keyHistory") or {}).get("events", [])) >= 1,
              repr(km_os_res))

        if rust_exe:
            with tempfile.TemporaryDirectory(prefix="ahk-km-rust-") as rtd:
                rust_out_file = os.path.join(rtd, "km_state.json").replace("\\", "/")
                km_rust_src = (
                    km_unit_src
                    + f"\nTry FileDelete('{rust_out_file}')\n"
                    + f"FileAppend(km.ExportStateJson(), '{rust_out_file}')\n"
                )
                km_rust = c.tool("run", {
                    "source": km_rust_src,
                    "interpreter": "rust-v2.1",
                    "headless": True,
                })
                raw_json = km_rust.get("console", "") or km_rust.get("output", "")
                if not raw_json and os.path.isfile(rust_out_file):
                    with open(rust_out_file, "r", encoding="utf-8") as rfh:
                        raw_json = rfh.read()
                km_rjson = json.loads(raw_json.partition("|norm=")[0] or "{}")
                check("KeyManager unit behavior works on rust-v2.1",
                      km_rust.get("ok") is True
                      and km_rjson.get("activeLayer") == "nav"
                      and km_rjson.get("conflictCount", 0) >= 2,
                      f"res={km_rust} json={km_rjson}")
    finally:
        c.close()

    # 8. Compact profile exposes `key_history` directly as primary tool.
    c_compact = HubClient(["--tool-profile", "compact"])
    try:
        names = [t.get("name") for t in c_compact.call("tools/list").get("result", {}).get("tools", [])]
        check("compact profile exposes key_history directly (<= 10 core tools)",
              "key_history" in names and len(names) <= 10,
              repr(names))
    finally:
        c_compact.close()

    print(f"\nGate 16 summary: {failures} failure(s)")
    sys.exit(1 if failures else 0)


if __name__ == "__main__":
    main()
