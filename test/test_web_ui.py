"""Gate 20: Embedded Live Inspector Web UI, SSE events, Auth, Co-Debug & Export tests."""
import http.client
import json
import os
import socket
import sys
import tempfile
import threading
import time
import urllib.error
import urllib.request

HERE = os.path.dirname(os.path.abspath(__file__))
sys.path.insert(0, HERE)
from test_protocol import HubClient  # noqa: E402


def http_req(host, port, method, path, body=None, headers=None):
    conn = http.client.HTTPConnection(host, port, timeout=12.0)
    try:
        conn.request(method, path, body=body, headers=headers or {})
        resp = conn.getresponse()
        raw = resp.read()
        return resp.status, dict(resp.getheaders()), raw
    finally:
        conn.close()


def main():
    failures = 0

    def check(name, cond, detail=""):
        nonlocal failures
        if cond:
            print(f"PASS  {name}")
        else:
            failures += 1
            print(f"FAIL  {name}: {detail}")

    tmp_appdata = tempfile.mkdtemp(prefix="ahk-webui-appdata-")
    disc_file = os.path.join(tmp_appdata, "ahk-mcp", "live-hub.json")
    mon_dir = os.path.join(tmp_appdata, "ahk-mcp-monitor")
    os.makedirs(mon_dir, exist_ok=True)
    mon_state = os.path.join(mon_dir, "state.json")
    with open(mon_state, "w", encoding="utf-8") as fh:
        json.dump({"theme": "nord", "pinned": True}, fh)

    c = HubClient(env={"LOCALAPPDATA": tmp_appdata})
    sse_stop = threading.Event()
    sse_events = []

    try:
        # 1. Start Live Inspector UI & DAP TCP via debug_ui MCP tool
        ui_res = c.tool("debug_ui", {"action": "start", "ui_port": 0, "dap_port": 0, "open_browser": False})
        port = int(ui_res.get("uiPort", 0))
        dap_port = int(ui_res.get("dapPort", 0))
        token = ui_res.get("uiToken", "")
        ui_url = ui_res.get("uiUrl", "")
        check("debug_ui(action='start') launches Web UI, DAP TCP & writes live-hub.json",
              ui_res.get("ok") is True and ui_res.get("uiRunning") is True and port > 0
              and ui_res.get("dapRunning") is True and dap_port > 0
              and len(token) == 32 and os.path.isfile(disc_file),
              repr(ui_res))

        with open(disc_file, "r", encoding="utf-8") as fh:
            disc = json.load(fh)
        check("live-hub.json advertises uiUrl, uiPort, uiToken & dapPort",
              disc.get("uiPort") == port and disc.get("dapPort") == dap_port and disc.get("uiUrl") == ui_url,
              repr(disc))

        # 2. Serve offline SPA HTML + /api/info + Host/Token security enforcement + monitor theme sync
        st, _, html_raw = http_req("127.0.0.1", port, "GET", "/")
        html = html_raw.decode("utf-8", errors="replace")
        check("GET / serves self-contained Live Inspector SPA HTML with embedded token & monitor theme",
              st == 200 and "AHK-MCP LIVE INSPECTOR" in html and token in html and "Render Window Now" in html
              and 'data-theme="nord"' in html and 'window.__AHK_MONITOR_THEME__="nord"' in html,
              f"status={st} len={len(html)}")

        st_info, _, info_raw = http_req("127.0.0.1", port, "GET", "/api/info")
        info = json.loads(info_raw.decode("utf-8"))
        check("GET /api/info returns matching port, pid, dapPort & monitorTheme",
              st_info == 200 and info.get("uiPort") == port and info.get("dapPort") == dap_port
              and info.get("monitorTheme") == "nord",
              repr(info))

        st_noauth, _, _ = http_req(
            "127.0.0.1", port, "POST", "/api/tool",
            body=json.dumps({"tool": "version", "arguments": {}}).encode("utf-8"),
            headers={"Content-Type": "application/json"},
        )
        st_badhost, _, _ = http_req(
            "127.0.0.1", port, "GET", "/api/info",
            headers={"Host": "evil.example"},
        )
        check("Security rejects missing X-AHK-Token (401) and non-loopback Host (403)",
              st_noauth == 401 and st_badhost == 403,
              f"noauth={st_noauth} badhost={st_badhost}")

        # 3. Connect SSE /api/events listener thread
        def sse_worker():
            conn = http.client.HTTPConnection("127.0.0.1", port, timeout=8.0)
            try:
                conn.request("GET", "/api/events")
                resp = conn.getresponse()
                cur_ev = ""
                cur_data = ""
                while not sse_stop.is_set():
                    line_b = resp.fp.readline()
                    if not line_b:
                        break
                    line = line_b.decode("utf-8", errors="replace").rstrip("\r\n")
                    if line.startswith("event:"):
                        cur_ev = line[6:].strip()
                    elif line.startswith("data:"):
                        cur_data = line[5:].strip()
                    elif line == "" and (cur_ev or cur_data):
                        sse_events.append((cur_ev, cur_data))
                        cur_ev = ""
                        cur_data = ""
            except Exception:
                pass
            finally:
                conn.close()

        t_sse = threading.Thread(target=sse_worker, daemon=True)
        t_sse.start()
        time.sleep(0.15)

        # 4. Co-Debugging: MCP launches live session; Web UI inspects snapshot, dispatches keys, evaluates REPL & exports
        src = (
            "#NoTrayIcon\n"
            "Persistent()\n"
            "InstallKeybdHook()\n"
            "counter := 42\n"
            "Hotkey('^+k', OnHit)\n"
            "OnHit(hk) {\n"
            "    global counter\n"
            "    counter += 1\n"
            "}\n"
            "g := Gui(, 'WebUiHiddenGui')\n"
            "g.Add('Text',, 'Shadow GUI text')\n"
            "g.Show('Hide')\n"
            "MsgBox('WebUI suppressed alert', 'WebUiDlg')\n"
            "Loop {\n"
            "    Sleep(40)\n"
            "}\n"
        )
        dl = c.tool("debug_launch", {
            "source": src,
            "interpreter": "v2.1",
            "stop_on_entry": False,
            "headless": True,
            "suppress_dialogs": True,
            "render_gui": False,
            "block_hooks": True,
            "trace": True,
        })
        sid = dl.get("sessionId", "")
        time.sleep(0.55)

        st_sess, _, sess_raw = http_req("127.0.0.1", port, "GET", "/api/sessions")
        sess_json = json.loads(sess_raw.decode("utf-8"))
        st_snap, _, snap_raw = http_req("127.0.0.1", port, "GET", f"/api/session/{sid}/snapshot")
        snap = json.loads(snap_raw.decode("utf-8"))

        dlgs = snap.get("dialogs", [])
        hks = snap.get("hotkeys", {}).get("hotkeys", [])
        guis = snap.get("guis", {}).get("windows", [])
        check("Web UI sees live MCP session, suppressed dialog, virtualized hotkey & memory GUI",
              st_sess == 200 and any(s.get("sessionId") == sid for s in sess_json.get("sessions", []))
              and st_snap == 200 and snap.get("ok") is True
              and any("WebUI suppressed alert" in str(d) for d in dlgs)
              and any(h.get("combo") == "^+K" for h in hks)
              and len(guis) >= 1,
              f"dlgs={dlgs!r} hks={hks!r} guis={guis!r}")

        # Web UI POST /api/tool runs running-mode Scratchpad eval & key dispatch
        st_ev, _, ev_raw = http_req(
            "127.0.0.1", port, "POST", "/api/tool",
            body=json.dumps({"tool": "eval", "arguments": {"session_id": sid, "expr": "counter + 8"}}).encode("utf-8"),
            headers={"Content-Type": "application/json", "X-AHK-Token": token},
        )
        ev_json = json.loads(ev_raw.decode("utf-8"))

        st_inj, _, inj_raw = http_req(
            "127.0.0.1", port, "POST", "/api/tool",
            body=json.dumps({
                "tool": "key_history",
                "arguments": {"session_id": sid, "action": "dispatch", "key": "^+k", "event": "press"},
            }).encode("utf-8"),
            headers={"Content-Type": "application/json", "X-AHK-Token": token},
        )
        inj_json = json.loads(inj_raw.decode("utf-8"))
        time.sleep(0.15)
        after_ev = c.tool("eval", {"session_id": sid, "expr": "counter"})
        check("Web UI /api/tool evaluates live REPL & dispatches a key visible to MCP co-debugger",
              st_ev == 200 and ev_json.get("ok") is True and str(ev_json.get("value")) == "50"
              and st_inj == 200 and inj_json.get("ok") is True
              and after_ev.get("ok") is True and str(after_ev.get("value")) == "43",
              repr((ev_json, inj_json, after_ev)))

        # Export endpoints
        st_eh, _, eh_raw = http_req("127.0.0.1", port, "GET", f"/api/session/{sid}/export.html")
        st_es, _, es_raw = http_req("127.0.0.1", port, "GET", f"/api/session/{sid}/export.speedscope.json")
        es_doc = json.loads(es_raw.decode("utf-8"))
        check("HTTP export endpoints serve interactive HTML and Speedscope JSON",
              st_eh == 200 and "window.__AHK_TRACE__=" in eh_raw.decode("utf-8", errors="replace")
              and st_es == 200 and "speedscope.app" in es_doc.get("$schema", ""),
              f"eh={st_eh} es={st_es}")

        st_theme, _, th_raw = http_req(
            "127.0.0.1", port, "POST", "/api/theme",
            body=json.dumps({"theme": "synthwave"}).encode("utf-8"),
            headers={"Content-Type": "application/json", "X-AHK-Token": token},
        )
        th_doc = json.loads(th_raw.decode("utf-8"))
        with open(mon_state, "r", encoding="utf-8") as fh:
            mon_after = json.load(fh)
        check("POST /api/theme updates monitor state.json while preserving existing settings",
              st_theme == 200 and th_doc.get("ok") is True and th_doc.get("theme") == "synthwave"
              and mon_after.get("theme") == "synthwave" and mon_after.get("pinned") is True,
              repr((st_theme, th_doc, mon_after)))

        c.tool("debug_terminate", {"session_id": sid})
        time.sleep(0.65)
        sse_types = {t for t, _ in sse_events}
        check("SSE /api/events streamed real-time session_created, dialog & theme sync events",
              {"session_created", "dialog", "theme"}.issubset(sse_types),
              repr(sse_events))
    finally:
        sse_stop.set()
        c.close()

    # Check live-hub.json cleanup after hub exit
    time.sleep(0.15)
    check("live-hub.json removed cleanly when hub exits",
          not os.path.exists(disc_file),
          disc_file)

    for root_dir, dirs, files in os.walk(tmp_appdata, topdown=False):
        for fn in files:
            try:
                os.remove(os.path.join(root_dir, fn))
            except OSError:
                pass
        for dn in dirs:
            try:
                os.rmdir(os.path.join(root_dir, dn))
            except OSError:
                pass
    try:
        os.rmdir(tmp_appdata)
    except OSError:
        pass

    print(f"Web UI summary: {failures} failure(s)")
    sys.exit(1 if failures else 0)


if __name__ == "__main__":
    main()
