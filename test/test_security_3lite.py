"""Gate 13 tests: 3-Lite security hardening across ahk-mcp and Rust ahk:
- Elastic RAM limit policy ("auto", "%", "4G", "unlimited")
- Job UIRestrictions & ActiveProcessLimit
- --lock-config runtime mutation lock
- Environment secret sanitization (vanilla & Rust)
- --rust-ahk-sha256 binary pinning
- --low-integrity execution on S:(ML;;;;;LW) isolated desktop
- --token-file + Rust --serve env token scrubbing"""
import hashlib
import json
import os
import shutil
import socket
import subprocess
import sys
import tempfile
import threading
import time

HERE = os.path.dirname(os.path.abspath(__file__))
ROOT = os.path.dirname(HERE)
PROJ = os.path.dirname(ROOT)
sys.path.insert(0, HERE)
from test_protocol import HubClient  # noqa: E402


def find_rust_ahk():
    candidates = [
        os.path.join(PROJ, "ahk", "target", "release", "ahk.exe"),
        os.path.join(PROJ, "ahk-security-3lite", "target", "release", "ahk.exe"),
    ]
    for p in candidates:
        if os.path.isfile(p):
            return p
    return ""


def sha256_file(path):
    h = hashlib.sha256()
    with open(path, "rb") as f:
        while True:
            chunk = f.read(65536)
            if not chunk:
                break
            h.update(chunk)
    return h.hexdigest()


def free_port():
    s = socket.socket(socket.AF_INET, socket.SOCK_STREAM)
    s.bind(("127.0.0.1", 0))
    port = s.getsockname()[1]
    s.close()
    return port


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
    check("Rust ahk binary available for 3-Lite tests", bool(rust_exe), rust_exe)
    if not rust_exe:
        return 1
    rust_sha = sha256_file(rust_exe)

    tmp = tempfile.mkdtemp(prefix="ahk-3lite-")
    empty_cfg = os.path.join(tmp, "empty.json")
    with open(empty_cfg, "w", encoding="utf-8") as f:
        json.dump({}, f)

    try:
        # 1. Default 3-Lite elastic policy & overrides
        c = HubClient(["--config", empty_cfg, "--rust-ahk", rust_exe])
        try:
            ver = c.tool("version")
            sec = ver.get("security", {})
            check("default 3-Lite policy is elastic auto + UI restrictions + sanitizeEnv",
                  sec.get("memoryLimit") == "auto"
                  and sec.get("resolvedMemoryLimitMB", 0) >= 512
                  and sec.get("uiRestrictions") is True
                  and sec.get("activeProcessLimit") == 32
                  and sec.get("sanitizeEnv") is True
                  and sec.get("isolateRustDesktop") is True,
                  repr(sec))
        finally:
            c.close()

        for flag_val, checker in [
            ("50%", lambda s: s.get("memoryLimit") == "50%" and abs(s.get("resolvedMemoryLimitMB", 0) - s.get("totalHostRAMMB", 0) * 0.5) <= 64),
            ("4G", lambda s: s.get("memoryLimit") == "4g" and s.get("resolvedMemoryLimitMB") == 4096),
            ("unlimited", lambda s: s.get("memoryLimit") == "unlimited" and s.get("resolvedMemoryLimitMB") == 0),
        ]:
            cm = HubClient(["--config", empty_cfg, "--mem-limit", flag_val])
            try:
                sec = cm.tool("version").get("security", {})
                check(f"--mem-limit {flag_val} resolves accurately", checker(sec), repr(sec))
            finally:
                cm.close()

        # 2. --lock-config blocks mutations in oracle_config & upstream_config
        c_lock = HubClient(["--config", empty_cfg, "--lock-config"])
        try:
            og = c_lock.tool("oracle_config", {"action": "get"})
            ul = c_lock.tool("upstream_config", {"action": "list"})
            oset = c_lock.tool("oracle_config", {"oracle": "v2", "sha256": "a" * 64})
            oclr = c_lock.tool("oracle_config", {"action": "clear"})
            uadd = c_lock.tool("upstream_config", {"action": "add", "name": "x", "command": "cmd.exe"})
            check("--lock-config allows get/list and blocks set/clear/add",
                  og.get("ok") is True and ul.get("ok") is True
                  and oset.get("ok") is False and "lock-config" in oset.get("error", "")
                  and oclr.get("ok") is False and "lock-config" in oclr.get("error", "")
                  and uadd.get("ok") is False and "lock-config" in uadd.get("error", ""),
                  repr((og, ul, oset, oclr, uadd)))
        finally:
            c_lock.close()

        # 3. Environment secret sanitization for both vanilla v2.1 and Rust rust-v2.1
        c_env = HubClient(
            ["--config", empty_cfg, "--rust-ahk", rust_exe],
            env={
                "MY_SECRET_TOKEN": "topsecret123",
                "OPENAI_API_KEY": "sk-test-999",
                "AHK_MCP_TOKEN": "hubtok-secret",
            },
        )
        try:
            env_script = (
                "#NoTrayIcon\n"
                'a := EnvGet("MY_SECRET_TOKEN")\n'
                'b := EnvGet("OPENAI_API_KEY")\n'
                'c := EnvGet("AHK_MCP_TOKEN")\n'
                't := EnvGet("TEMP")\n'
                'FileAppend(a "|" b "|" c "|" (t != "" ? "HAS_TEMP" : "NO_TEMP"), "*")\n'
            )
            r_van = c_env.tool("run", {"source": env_script, "interpreter": "v2.1"})
            r_rst = c_env.tool("run", {"source": env_script, "interpreter": "rust-v2.1"})
            r_rst_out = r_rst.get("console") if isinstance(r_rst.get("output"), list) else r_rst.get("output")
            check("secret env vars stripped for vanilla v2.1 and Rust rust-v2.1",
                  r_van.get("ok") is True and r_van.get("output") == "|||HAS_TEMP"
                  and r_rst.get("ok") is True and r_rst_out == "|||HAS_TEMP",
                  repr((r_van, r_rst)))
        finally:
            c_env.close()

        # 4. --rust-ahk-sha256 pinning (pass + mismatch rejection)
        c_pin_ok = HubClient(["--config", empty_cfg, "--rust-ahk", rust_exe, "--rust-ahk-sha256", rust_sha])
        try:
            r_ok = c_pin_ok.tool("run", {"source": 'FileAppend("pin-ok", "*")\n', "interpreter": "rust-v2.1"})
            check("--rust-ahk-sha256 matching digest allows execution",
                  r_ok.get("ok") is True and "pin-ok" in r_ok.get("output", ""),
                  repr(r_ok))
        finally:
            c_pin_ok.close()

        c_pin_bad = HubClient(["--config", empty_cfg, "--rust-ahk", rust_exe, "--rust-ahk-sha256", "0" * 64])
        try:
            r_bad = c_pin_bad.tool("run", {"source": 'FileAppend("should-not-run", "*")\n', "interpreter": "rust-v2.1"})
            check("--rust-ahk-sha256 mismatch rejects execution",
                  r_bad.get("ok") is False and "SHA-256 mismatch" in r_bad.get("error", ""),
                  repr(r_bad))
        finally:
            c_pin_bad.close()

        # 5. --low-integrity mode: Rust ahk initializes cleanly on S:(ML;;;;;LW) isolated desktop and cannot write to Medium-Integrity folder
        med_dir = os.path.join(tmp, "med_protected")
        os.makedirs(med_dir, exist_ok=True)
        blocked_file = os.path.join(med_dir, "escape.txt")
        c_low = HubClient(["--config", empty_cfg, "--rust-ahk", rust_exe, "--low-integrity"])
        try:
            ver_low = c_low.tool("version")
            low_script = (
                'x := 6 * 7\n'
                'MsgBox "low-ok=" x\n'
                'try {\n'
                f'    FileAppend("escape", "{blocked_file}")\n'
                '} catch {\n'
                '}\n'
                'FileAppend("done=" x, "*")\n'
            )
            r_low = c_low.tool("run", {"source": low_script, "interpreter": "rust-v2.1"})
            check("--low-integrity runs Rust ahk on isolated desktop and blocks Medium-Integrity write",
                  ver_low.get("security", {}).get("lowIntegrity") is True
                  and ver_low.get("rustAhk", {}).get("lowIntegrity") is True
                  and r_low.get("ok") is True
                  and "done=42" in r_low.get("output", "")
                  and "low-ok=42" in r_low.get("output", "")
                  and not os.path.exists(blocked_file),
                  repr((ver_low.get("security"), r_low)))
        finally:
            c_low.close()

        # 6. --token-file + Rust --serve token scrubbing
        tok_file = os.path.join(tmp, "serve.token")
        with open(tok_file, "w", encoding="utf-8") as f:
            f.write("secret-file-token-3lite\n")
        port = free_port()
        srv_env = os.environ.copy()
        srv_env.pop("AHK_MCP_TOKEN", None)
        srv_env["AHK_MCP_TOKEN_FILE"] = tok_file
        srv_proc = subprocess.Popen(
            [rust_exe, f"--serve=127.0.0.1:{port}"],
            stdout=subprocess.DEVNULL,
            stderr=subprocess.PIPE,
            env=srv_env,
        )
        srv_err_tail = []

        def _drain_srv_err():
            for raw in srv_proc.stderr:
                srv_err_tail.append(raw.decode("utf-8", "replace").rstrip("\r\n"))
                if len(srv_err_tail) > 64:
                    srv_err_tail.pop(0)

        threading.Thread(target=_drain_srv_err, daemon=True).start()
        try:
            # Wait for port to come up
            deadline = time.time() + 10.0
            while time.time() < deadline:
                if srv_proc.poll() is not None:
                    break
                try:
                    with socket.create_connection(("127.0.0.1", port), timeout=0.5):
                        break
                except OSError:
                    time.sleep(0.05)

            c_tok = HubClient([
                "--config", empty_cfg,
                "--rust-ahk-tcp", f"127.0.0.1:{port}",
                "--token-file", tok_file,
            ])
            try:
                tok_script = (
                    't := EnvGet("AHK_MCP_TOKEN")\n'
                    'FileAppend("tok=[" t "]|val=" (20 + 22), "*")\n'
                )
                r_tok = c_tok.tool("run", {"source": tok_script, "interpreter": "rust-v2.1"})
                check("--token-file authenticates to Rust --serve and AHK_MCP_TOKEN is scrubbed from scripts",
                      r_tok.get("ok") is True and "tok=[]|val=42" in r_tok.get("output", ""),
                      repr(r_tok))
            finally:
                c_tok.close()
        finally:
            srv_proc.kill()
            srv_proc.wait(timeout=5)

        # 7. Hub stdin --max-frame-bytes cap rejects oversized line & keeps connection alive
        c_mfb = HubClient(["--config", empty_cfg, "--max-frame-bytes", "8192"])
        try:
            oversized = json.dumps({
                "jsonrpc": "2.0",
                "id": 901,
                "method": "ping",
                "pad": "A" * 10240,
            })
            c_mfb.send_raw(oversized)
            err_line = c_mfb.recv(timeout=10)
            err_doc = json.loads(err_line)
            v_after = c_mfb.tool("version")
            check("hub stdin --max-frame-bytes rejects oversized JSON-RPC line with -32600 and stays healthy",
                  err_doc.get("error", {}).get("code") == -32600
                  and "max_frame_bytes" in err_doc.get("error", {}).get("message", "")
                  and v_after.get("ok") is True,
                  repr((err_doc, v_after.get("ok"))))
        finally:
            c_mfb.close()

        # 8. Stdio upstream 3-Lite: ambient secret stripping + explicit spec.env + max_frame_bytes cap
        up_mock = os.path.join(tmp, "up_mock.py")
        with open(up_mock, "w", encoding="utf-8") as f:
            f.write(
                "import json, os, sys\n"
                "for raw in sys.stdin:\n"
                "    raw = raw.strip()\n"
                "    if not raw:\n"
                "        continue\n"
                "    req = json.loads(raw)\n"
                "    rid = req.get('id')\n"
                "    if rid is None:\n"
                "        continue\n"
                "    m = req.get('method', '')\n"
                "    if m == 'initialize':\n"
                "        res = {'protocolVersion': '2025-03-26', 'capabilities': {'tools': {}}, 'serverInfo': {'name': 'm3', 'version': '1'}}\n"
                "    elif m == 'tools/list':\n"
                "        res = {'tools': [\n"
                "            {'name': 'env_probe', 'description': 'probe', 'inputSchema': {'type': 'object', 'properties': {}}},\n"
                "            {'name': 'huge', 'description': 'huge', 'inputSchema': {'type': 'object', 'properties': {}}},\n"
                "        ]}\n"
                "    elif m == 'tools/call':\n"
                "        tn = req.get('params', {}).get('name', '')\n"
                "        if tn == 'env_probe':\n"
                "            payload = json.dumps({'secret': os.environ.get('OPENAI_API_KEY', ''), 'explicit': os.environ.get('EXPLICIT_UP_VAR', '')})\n"
                "        else:\n"
                "            payload = 'Z' * 16384\n"
                "        res = {'content': [{'type': 'text', 'text': payload}]}\n"
                "    else:\n"
                "        res = {}\n"
                "    sys.stdout.write(json.dumps({'jsonrpc': '2.0', 'id': rid, 'result': res}) + '\\n')\n"
                "    sys.stdout.flush()\n"
            )
        up_cfg = os.path.join(tmp, "up3.json")
        with open(up_cfg, "w", encoding="utf-8") as f:
            json.dump({
                "security": {"sanitizeEnv": True, "maxFrameBytes": 8192},
                "upstreams": {
                    "mock3": {
                        "command": sys.executable,
                        "args": ["-I", "-u", up_mock],
                        "env": {"EXPLICIT_UP_VAR": "keep-explicit"},
                        "exposure": "direct",
                    }
                },
            }, f)
        c_up = HubClient(["--config", up_cfg], env={"OPENAI_API_KEY": "sk-ambient-999"})
        try:
            c_up.call("tools/list", timeout=20)
            env_res = c_up.tool("upstream_call", {"upstream": "mock3", "tool": "env_probe"})
            env_json = env_res.get("json", {})
            huge_res = c_up.tool("upstream_call", {"upstream": "mock3", "tool": "huge"})
            check("stdio upstream strips ambient secret while keeping explicit spec.env",
                  env_res.get("ok") is True
                  and env_json.get("secret") == ""
                  and env_json.get("explicit") == "keep-explicit",
                  repr(env_res))
            check("stdio upstream rejects response exceeding security.maxFrameBytes",
                  huge_res.get("ok") is False
                  and "max_frame_bytes" in huge_res.get("error", ""),
                  repr(huge_res))
        finally:
            c_up.close()
    finally:
        shutil.rmtree(tmp, ignore_errors=True)

    print(f"Security 3-Lite summary: {failures} failure(s)")
    return 1 if failures else 0


if __name__ == "__main__":
    sys.exit(main())
