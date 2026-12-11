"""Gate 15 tests: Oracle downloader, Zip-Slip guard, custom install mapping, & AHK_MCP_ORACLES_DIR."""
import http.server
import io
import json
import os
import shutil
import socketserver
import struct
import sys
import tempfile
import threading
import zipfile

HERE = os.path.dirname(os.path.abspath(__file__))
ROOT = os.path.dirname(HERE)
TOOLS = os.path.join(ROOT, "tools")
sys.path.insert(0, HERE)
sys.path.insert(0, TOOLS)

import fetch_oracles as fo  # noqa: E402
from test_protocol import HubClient  # noqa: E402


def make_minimal_pe(bits):
    """Creates a minimal syntactically valid x64 or x86 PE image (for inspect_pe + router validation)."""
    buf = bytearray(0x200)
    buf[0:2] = b"MZ"
    lfanew = 0x80
    struct.pack_into("<I", buf, 0x3C, lfanew)
    buf[lfanew:lfanew + 4] = b"PE\x00\x00"
    machine = 0x8664 if bits == 64 else 0x014C
    struct.pack_into("<H", buf, lfanew + 4, machine)
    struct.pack_into("<H", buf, lfanew + 20, 0xE0 if bits == 32 else 0xF0)  # SizeOfOptionalHeader
    magic = 0x020B if bits == 64 else 0x010B
    struct.pack_into("<H", buf, lfanew + 24, magic)
    return bytes(buf)


def build_zip_bytes(entries):
    bio = io.BytesIO()
    with zipfile.ZipFile(bio, "w", compression=zipfile.ZIP_DEFLATED) as zf:
        for name, data in entries.items():
            zf.writestr(name, data)
    return bio.getvalue()


def main():
    failures = 0

    def check(name, cond, detail=""):
        nonlocal failures
        if cond:
            print(f"PASS  {name}")
        else:
            failures += 1
            print(f"FAIL  {name}: {detail}")

    pe64 = make_minimal_pe(64)
    pe32 = make_minimal_pe(32)

    assets = {
        "/dl/AutoHotkey_1.1.37.02.zip": build_zip_bytes({
            "AutoHotkeyU64.exe": pe64,
            "AutoHotkeyU32.exe": pe32,
        }),
        "/dl/AutoHotkey_2.0.33.zip": build_zip_bytes({
            "AutoHotkey64.exe": pe64,
            "AutoHotkey32.exe": pe32,
        }),
        "/dl/AutoHotkey_2.1-alpha.40.zip": build_zip_bytes({
            "AutoHotkey64.exe": pe64,
            "AutoHotkey32.exe": pe32,
        }),
        "/HotKeyIt/ahkdll-v1-release/archive/refs/heads/master.zip": build_zip_bytes({
            "ahkdll-v1-release-master/x64w/AutoHotkey.exe": pe64,
            "ahkdll-v1-release-master/Win32w/AutoHotkey.exe": pe32,
            "ahkdll-v1-release-master/x64w/AutoHotkey.dll": b"dll-stub",
        }),
        "/HotKeyIt/ahkdll-v2-release/archive/refs/heads/master.zip": build_zip_bytes({
            "ahkdll-v2-release-master/x64w/AutoHotkey.exe": pe64,
            "ahkdll-v2-release-master/Win32w/AutoHotkey.exe": pe32,
            "ahkdll-v2-release-master/x64w/AutoHotkey.dll": b"dll-stub",
        }),
    }

    class MockGitHubHandler(http.server.BaseHTTPRequestHandler):
        def log_message(self, fmt, *args):
            return

        def do_GET(self):
            base = f"http://127.0.0.1:{self.server.server_address[1]}"
            if self.path.startswith("/repos/AutoHotkey/AutoHotkey/releases"):
                body = json.dumps([
                    {
                        "tag_name": "v2.1-alpha.40",
                        "draft": False,
                        "prerelease": True,
                        "assets": [{"name": "AutoHotkey_2.1-alpha.40.zip", "browser_download_url": f"{base}/dl/AutoHotkey_2.1-alpha.40.zip", "size": 100}],
                    },
                    {
                        "tag_name": "v2.0.33",
                        "draft": False,
                        "prerelease": False,
                        "assets": [{"name": "AutoHotkey_2.0.33.zip", "browser_download_url": f"{base}/dl/AutoHotkey_2.0.33.zip", "size": 100}],
                    },
                    {
                        "tag_name": "v1.1.37.02",
                        "draft": False,
                        "prerelease": False,
                        "assets": [{"name": "AutoHotkey_1.1.37.02.zip", "browser_download_url": f"{base}/dl/AutoHotkey_1.1.37.02.zip", "size": 100}],
                    },
                ]).encode("utf-8")
                self.send_response(200)
                self.send_header("Content-Type", "application/json")
                self.end_headers()
                self.wfile.write(body)
                return

            if self.path in ("/repos/HotKeyIt/ahkdll-v1-release", "/repos/HotKeyIt/ahkdll-v2-release"):
                body = json.dumps({"default_branch": "master"}).encode("utf-8")
                self.send_response(200)
                self.send_header("Content-Type", "application/json")
                self.end_headers()
                self.wfile.write(body)
                return

            if "/commits/" in self.path:
                body = json.dumps({"sha": "deadbeef1234567890"}).encode("utf-8")
                self.send_response(200)
                self.send_header("Content-Type", "application/json")
                self.end_headers()
                self.wfile.write(body)
                return

            if self.path in assets:
                data = assets[self.path]
                self.send_response(200)
                self.send_header("Content-Type", "application/zip")
                self.send_header("Content-Length", str(len(data)))
                self.end_headers()
                self.wfile.write(data)
                return

            self.send_response(404)
            self.end_headers()

    class ReusableServer(socketserver.ThreadingMixIn, http.server.HTTPServer):
        daemon_threads = True

    srv = ReusableServer(("127.0.0.1", 0), MockGitHubHandler)
    port = srv.server_address[1]
    threading.Thread(target=srv.serve_forever, daemon=True).start()

    tmp = tempfile.mkdtemp(prefix="ahk-fetch-test-")
    try:
        oracles_dir = os.path.join(tmp, "oracles")
        cfg_path = os.path.join(tmp, "oracles.json")
        # Seed existing config keys to confirm non-destructive preservation
        with open(cfg_path, "w", encoding="utf-8") as f:
            json.dump({
                "toolProfile": "compact",
                "rustAhk": "C:\\custom\\ahk.exe",
                "security": {"memoryLimit": "auto", "lockConfig": True},
                "pipelines": {"demo": {"nodes": []}},
            }, f)

        base_url = f"http://127.0.0.1:{port}"
        rc = fo.main([
            "--dir", oracles_dir,
            "--config", cfg_path,
            "--github-api-base", base_url,
            "--github-web-base", base_url,
            "download", "all", "--verify",
        ])
        with open(cfg_path, "r", encoding="utf-8") as f:
            cfg = json.load(f)
        manifest_file = os.path.join(oracles_dir, "manifest.json")
        expected_files = [
            os.path.join(oracles_dir, "v1", "AutoHotkeyU64.exe"),
            os.path.join(oracles_dir, "v1", "AutoHotkeyU32.exe"),
            os.path.join(oracles_dir, "v2", "AutoHotkey64.exe"),
            os.path.join(oracles_dir, "v2", "AutoHotkey32.exe"),
            os.path.join(oracles_dir, "v2.1", "AutoHotkey64.exe"),
            os.path.join(oracles_dir, "v2.1", "AutoHotkey32.exe"),
            os.path.join(oracles_dir, "h-v1", "x64w", "AutoHotkey.exe"),
            os.path.join(oracles_dir, "h-v1", "Win32w", "AutoHotkey.exe"),
            os.path.join(oracles_dir, "h-v2", "x64w", "AutoHotkey.exe"),
            os.path.join(oracles_dir, "h-v2", "Win32w", "AutoHotkey.exe"),
            os.path.join(oracles_dir, "h-v2", "x64w", "AutoHotkey.dll"),
        ]
        check("download all fetches & organizes all 5 families and preserves oracles.json keys",
              rc == 0
              and os.path.isfile(manifest_file)
              and all(os.path.isfile(p) for p in expected_files)
              and len(cfg.get("oracles", {})) == 10
              and cfg.get("toolProfile") == "compact"
              and cfg.get("rustAhk") == "C:\\custom\\ahk.exe"
              and cfg.get("security", {}).get("lockConfig") is True
              and "demo" in cfg.get("pipelines", {}),
              repr((rc, len(cfg.get("oracles", {})))))

        # 2. Zip-Slip protection rejects directory traversal
        bad_zip = os.path.join(tmp, "evil.zip")
        with open(bad_zip, "wb") as f:
            f.write(build_zip_bytes({"../../evil.exe": pe64}))
        zip_err = False
        try:
            fo.safe_extract_zip(bad_zip, os.path.join(tmp, "safe_out"))
        except ValueError:
            zip_err = True
        check("safe_extract_zip blocks ../../ zip-slip traversal",
              zip_err and not os.path.exists(os.path.join(tmp, "evil.exe")),
              repr(zip_err))

        # 3. Custom installation mapping (`use`) for directory, single file, and architecture rejection
        custom_v2_dir = os.path.join(tmp, "my_custom_v2")
        os.makedirs(custom_v2_dir, exist_ok=True)
        with open(os.path.join(custom_v2_dir, "AutoHotkey64.exe"), "wb") as f:
            f.write(pe64)
        with open(os.path.join(custom_v2_dir, "AutoHotkey32.exe"), "wb") as f:
            f.write(pe32)
        custom_v1_64 = os.path.join(tmp, "MyV1x64.exe")
        with open(custom_v1_64, "wb") as f:
            f.write(pe64)

        rc_use = fo.main([
            "--dir", oracles_dir,
            "--config", cfg_path,
            "use", f"v2={custom_v2_dir}", f"v1={custom_v1_64}",
        ])
        with open(cfg_path, "r", encoding="utf-8") as f:
            cfg2 = json.load(f)
        check("use maps custom directory (x64+x86) and custom single exe cleanly",
              rc_use == 0
              and "my_custom_v2" in cfg2["oracles"]["v2"]["path"]
              and "my_custom_v2" in cfg2["oracles"]["v2-x86"]["path"]
              and cfg2["oracles"]["v1"]["path"].endswith("MyV1x64.exe"),
              repr(cfg2.get("oracles", {}).get("v2")))

        mismatch_err = False
        try:
            fo.apply_custom_use([f"v2-x86={custom_v1_64}"], fo.load_profiles(), oracles_dir=oracles_dir)
        except ValueError:
            mismatch_err = True
        check("use rejects 64-bit PE mapped to 32-bit oracle slot", mismatch_err, repr(mismatch_err))

        # 4. Suggest returns common installer paths & finds organized dir
        sugs = fo.suggest_common_paths("v2", oracles_dir=oracles_dir, project_root=tmp)
        check("suggest lists organized + Program Files common paths and marks existing organized install",
              any(s["exists"] and s["label"] == "organized" for s in sugs)
              and any("Program Files" in s["dir"] for s in sugs),
              repr(sugs))

        # 5. Live ahk-mcp.exe auto-discovers AHK_MCP_ORACLES_DIR without --config
        real_oracles = os.path.join(ROOT, "oracles")
        if os.path.isdir(os.path.join(real_oracles, "v2")):
            c_auto = HubClient(env={"AHK_MCP_ORACLES_DIR": real_oracles})
            try:
                ver = c_auto.tool("version")
                vo = ver.get("oracles", {})
                norm_root = fo.to_config_path(real_oracles).lower()
                check("ahk-mcp.exe auto-discovers AHK_MCP_ORACLES_DIR binaries cleanly",
                      ver.get("ok") is True
                      and "v2" in vo and vo["v2"]["path"].lower().startswith(norm_root)
                      and "h-v2" in vo and vo["h-v2"]["path"].lower().startswith(norm_root),
                      repr({k: v.get("path") for k, v in vo.items()}))
            finally:
                c_auto.close()
        else:
            check("ahk-mcp.exe auto-discovers AHK_MCP_ORACLES_DIR binaries cleanly", False, "ROOT/oracles/v2 missing")
    finally:
        srv.shutdown()
        srv.server_close()
        shutil.rmtree(tmp, ignore_errors=True)

    print(f"Fetch Oracles summary: {failures} failure(s)")
    return 1 if failures else 0


if __name__ == "__main__":
    sys.exit(main())
