"""Gate 8 tests: user-configurable oracle paths, config JSON, CLI/env overrides,
live `oracle_config` MCP tool, and `tools/probe_profile.py --set-hash`."""
import json
import os
import shutil
import subprocess
import sys
import tempfile

HERE = os.path.dirname(os.path.abspath(__file__))
ROOT = os.path.dirname(HERE)
PROFILES_DIR = os.path.join(ROOT, "profiles")
PROBE_SCRIPT = os.path.join(ROOT, "tools", "probe_profile.py")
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

    tmp = tempfile.mkdtemp(prefix="ahk-oracle-cfg-")
    try:
        # Discover default vanilla paths & hashes first
        c0 = HubClient(["--config", os.path.join(tmp, "initial.json")])
        try:
            ver0 = c0.tool("version")
            oracles0 = ver0.get("oracles", {})
            v2_info = oracles0.get("v2", {})
            v2_path = v2_info.get("path", "")
            v2_sha = v2_info.get("sha256", "")
            v1_info = oracles0.get("v1", {})
            v1_path = v1_info.get("path", "")
            v1_sha = v1_info.get("sha256", "")
            check("baseline v2/v1 available for config tests",
                  bool(v2_path and v2_sha and v1_path and v1_sha),
                  repr((v2_info, v1_info)))
        finally:
            c0.close()

        if not (v2_path and v2_sha and v1_path and v1_sha):
            return 1

        # Create clean user-pointed copies in temp folder
        custom_dir = os.path.join(tmp, "user_ahk")
        os.makedirs(custom_dir, exist_ok=True)
        custom_v2_path = os.path.join(custom_dir, "MyCustomV2.exe")
        shutil.copy2(v2_path, custom_v2_path)
        env_v2_path = os.path.join(custom_dir, "EnvV2.exe")
        shutil.copy2(v2_path, env_v2_path)
        empty_profiles = os.path.join(tmp, "empty_profiles")
        os.makedirs(empty_profiles, exist_ok=True)

        fake_hash_a = "a" * 64
        fake_hash_b = "b" * 64
        fake_hash_c = "c" * 64

        c_cli = HubClient([
            "--profiles-dir", empty_profiles,
            "--config", os.path.join(tmp, "unused_cli.json"),
            "--oracle", f"my-v2={custom_v2_path}",
            "--hash", f"my-v2=SHA256:{v2_sha.upper()}",
            "--hash", f"v1={fake_hash_a}",
        ])
        try:
            ver = c_cli.tool("version")
            oracles = ver.get("oracles", {})
            my_v2 = oracles.get("my-v2", {})
            v1_ov = oracles.get("v1", {})
            lc = ver.get("latestChecksums", {})
            check("CLI --oracle + --hash marks custom oracle matched & latest",
                  os.path.normcase(my_v2.get("path", "")) == os.path.normcase(custom_v2_path)
                  and my_v2.get("pinned") is True
                  and my_v2.get("hashOverridden") is True
                  and my_v2.get("checksumMatched") is True
                  and my_v2.get("isLatestChecksum") is True
                  and my_v2.get("expectedLatestSha256") == v2_sha
                  and lc.get("my-v2", {}).get("overridden") is True,
                  repr((my_v2, lc.get("my-v2"))))
            check("CLI --hash mismatch sets checksumMatched=false even on real binary",
                  v1_ov.get("hashOverridden") is True
                  and v1_ov.get("checksumMatched") is False
                  and v1_ov.get("isLatestChecksum") is False
                  and v1_ov.get("expectedLatestSha256") == fake_hash_a,
                  repr(v1_ov))
            run_custom = c_cli.tool("run", {
                "interpreter": "my-v2",
                "source": '#NoTrayIcon\nFileAppend("cfg-ok", "*")\n',
            })
            check("run works with custom CLI --oracle name",
                  run_custom.get("ok") is True and run_custom.get("output") == "cfg-ok",
                  repr(run_custom))
        finally:
            c_cli.close()

        cfg_file = os.path.join(tmp, "user_oracles.json")
        with open(cfg_file, "w", encoding="utf-8") as f:
            json.dump({
                "hashes": {
                    "v2": {"sha256": fake_hash_a, "version": "2.0-cfg"},
                    "v1": fake_hash_b,
                },
                "oracles": {
                    "v2": custom_v2_path,
                    "alt-v1": {"path": v1_path, "sha256": v1_sha, "version": "1.1-alt"},
                },
            }, f, indent=2)

        # CLI --hash overrides config; env AHK_MCP_HASH_V1 overrides config v1 hash; CLI --oracle beats env
        c_prec = HubClient(
            extra_args=[
                "--config", cfg_file,
                "--hash", f"v2={v2_sha}",
            ],
            env={
                "AHK_MCP_ORACLE_V2": env_v2_path,
                "AHK_MCP_HASH_V1": fake_hash_c,
            },
        )
        try:
            ver_p = c_prec.tool("version")
            or_p = ver_p.get("oracles", {})
            lc_p = ver_p.get("latestChecksums", {})
            check("precedence: env path overrides config, CLI hash overrides config, env hash overrides config",
                  os.path.normcase(or_p.get("v2", {}).get("path", "")) == os.path.normcase(env_v2_path)
                  and or_p.get("v2", {}).get("checksumMatched") is True
                  and or_p.get("v2", {}).get("hashOverridden") is True
                  and or_p.get("alt-v1", {}).get("checksumMatched") is True
                  and or_p.get("alt-v1", {}).get("profileVersion") == "1.1-alt"
                  and or_p.get("v1", {}).get("expectedLatestSha256") == fake_hash_c
                  and lc_p.get("v2", {}).get("profileSha256") == v2_sha,
                  repr((or_p.get("v2"), or_p.get("alt-v1"), or_p.get("v1"))))
        finally:
            c_prec.close()

        saved_cfg = os.path.join(tmp, "persisted.json")
        c_live = HubClient(["--config", saved_cfg])
        try:
            g0 = c_live.tool("oracle_config", {"action": "get"})
            check("oracle_config get succeeds",
                  g0.get("ok") is True and g0.get("action") == "get"
                  and os.path.normcase(g0.get("configPath", "")) == os.path.normcase(saved_cfg),
                  repr(g0))

            # Invalid SHA-256 & nonexistent path rejected cleanly without mutating state
            bad_sha = c_live.tool("oracle_config", {"oracle": "v2", "sha256": "not-hex"})
            bad_path = c_live.tool("oracle_config", {"oracle": "v2", "path": os.path.join(tmp, "missing.exe")})
            check("oracle_config rejects bad sha256 and missing path",
                  bad_sha.get("ok") is False and bad_path.get("ok") is False,
                  repr((bad_sha, bad_path)))

            # Live set new custom path + mismatch hash, then adopt_current_hash, then save
            s1 = c_live.tool("oracle_config", {
                "oracle": "v2",
                "path": custom_v2_path,
                "sha256": fake_hash_b,
                "version": "2.0.99-custom",
            })
            v2_s1 = s1.get("oracles", {}).get("v2", {})
            check("oracle_config set path + hash updates immediately",
                  s1.get("ok") is True
                  and os.path.normcase(v2_s1.get("path", "")) == os.path.normcase(custom_v2_path)
                  and v2_s1.get("pinned") is True
                  and v2_s1.get("hashOverridden") is True
                  and v2_s1.get("checksumMatched") is False
                  and v2_s1.get("expectedLatestSha256") == fake_hash_b,
                  repr(v2_s1))

            s2 = c_live.tool("oracle_config", {
                "oracle": "v2",
                "adopt_current_hash": True,
                "version": "2.0.33-adopted",
                "save": True,
            })
            v2_s2 = s2.get("oracles", {}).get("v2", {})
            check("oracle_config adopt_current_hash + save persists valid config JSON",
                  s2.get("ok") is True and s2.get("saved") is True
                  and v2_s2.get("checksumMatched") is True
                  and v2_s2.get("isLatestChecksum") is True
                  and v2_s2.get("profileVersion") == "2.0.33-adopted"
                  and os.path.isfile(saved_cfg),
                  repr(v2_s2))

            # Clear hash & path overrides -> reverts to auto-discovered default & profiles/*.json
            clr = c_live.tool("oracle_config", {"action": "clear", "oracle": "v2"})
            v2_clr = clr.get("oracles", {}).get("v2", {})
            check("oracle_config clear restores default path and profile hash",
                  clr.get("ok") is True
                  and v2_clr.get("pinned") is False
                  and v2_clr.get("hashOverridden") is False
                  and v2_clr.get("checksumMatched") is True,
                  repr(v2_clr))

            # Reload saved config + profiles
            rld = c_live.tool("oracle_config", {"action": "reload", "config_path": saved_cfg})
            v2_rld = rld.get("oracles", {}).get("v2", {})
            check("oracle_config reload restores persisted config",
                  rld.get("ok") is True
                  and os.path.normcase(v2_rld.get("path", "")) == os.path.normcase(custom_v2_path)
                  and v2_rld.get("hashOverridden") is True
                  and v2_rld.get("profileVersion") == "2.0.33-adopted",
                  repr(v2_rld))
        finally:
            c_live.close()

        c_envcfg = HubClient(env={"AHK_MCP_CONFIG": saved_cfg})
        try:
            ver_ec = c_envcfg.tool("version")
            v2_ec = ver_ec.get("oracles", {}).get("v2", {})
            check("AHK_MCP_CONFIG env auto-loads saved oracles JSON",
                  os.path.normcase(v2_ec.get("path", "")) == os.path.normcase(custom_v2_path)
                  and v2_ec.get("hashOverridden") is True
                  and v2_ec.get("profileVersion") == "2.0.33-adopted",
                  repr(v2_ec))
        finally:
            c_envcfg.close()

        tmp_profiles = os.path.join(tmp, "prof_copy")
        shutil.copytree(PROFILES_DIR, tmp_profiles)
        latest_v2_prof = None
        for fn in sorted(os.listdir(tmp_profiles)):
            if not fn.endswith(".json"):
                continue
            cand_p = os.path.join(tmp_profiles, fn)
            with open(cand_p, "r", encoding="utf-8") as f:
                doc = json.load(f)
            if doc.get("oracle") == "v2" and doc.get("isLatest") is True:
                latest_v2_prof = cand_p
                break
        pp = subprocess.run(
            [sys.executable, "-I", PROBE_SCRIPT, "--profiles-dir", tmp_profiles,
             "--set-hash", f"v2={fake_hash_a}"],
            capture_output=True, text=True, check=False,
        )
        swapped_prof = {}
        if latest_v2_prof and os.path.isfile(latest_v2_prof):
            with open(latest_v2_prof, "r", encoding="utf-8") as f:
                swapped_prof = json.load(f)
        check("probe_profile.py --set-hash swaps sha256 in target profile",
              pp.returncode == 0 and swapped_prof.get("sha256") == fake_hash_a,
              repr((pp.returncode, pp.stdout, pp.stderr, latest_v2_prof, swapped_prof.get("sha256"))))

    finally:
        shutil.rmtree(tmp, ignore_errors=True)

    print(f"Oracle config summary: {failures} failure(s)")
    return 1 if failures else 0


if __name__ == "__main__":
    sys.exit(main())
