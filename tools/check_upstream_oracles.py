#!/usr/bin/env python3
# SPDX-License-Identifier: AGPL-3.0-only
"""Detects new upstream AutoHotkey / AutoHotkey_H releases and updates Tier-1 profiles.

Reuses `tools/fetch_oracles.py` and `tools/probe_profile.py` so the weekly GitHub
Actions watcher (`.github/workflows/watch-autohotkey.yml`) stays clean, auditable,
and locally testable.

Usage:
  python3 tools/check_upstream_oracles.py
  python3 tools/check_upstream_oracles.py --update --report-file .dist/oracle-update.md
  python3 tools/check_upstream_oracles.py --self-test
"""
import argparse
import json
import os
import re
import sys
import tempfile

HERE = os.path.dirname(os.path.abspath(__file__))
ROOT = os.path.dirname(HERE)
if HERE not in sys.path:
    sys.path.insert(0, HERE)

import fetch_oracles as fo  # noqa: E402
import probe_profile as pp  # noqa: E402


def _safe_label(family, version, bits):
    arch = "x64" if bits == 64 else "x86"
    if family in ("h-v1", "h-v2"):
        return f"ahk-{family}-{arch}"
    clean_ver = re.sub(r"[^A-Za-z0-9._-]", "-", version.lstrip("vV"))
    return f"ahk-v{clean_ver}-{arch}"


def _read_lf(path):
    with open(path, "r", encoding="utf-8", newline="") as f:
        return f.read().replace("\r\n", "\n")


def _write_lf(path, content):
    with open(path, "w", encoding="utf-8", newline="\n") as f:
        f.write(content.replace("\r\n", "\n"))


def update_oracles_example(root, latest_profiles):
    p = os.path.join(root, "oracles.example.json")
    if not os.path.isfile(p):
        return False
    doc = json.loads(_read_lf(p))
    oracles = doc.get("oracles")
    if not isinstance(oracles, dict):
        return False
    changed = False
    for oname, entry in sorted(latest_profiles.items()):
        if oname in oracles and isinstance(oracles[oname], dict):
            sha = entry.get("sha256", "")
            ver = entry.get("version", "")
            if sha and oracles[oname].get("sha256") != sha:
                oracles[oname]["sha256"] = sha
                changed = True
            if ver and oracles[oname].get("version") != ver:
                oracles[oname]["version"] = ver
                changed = True
    if changed:
        _write_lf(p, json.dumps(doc, indent=2) + "\n")
    return changed


def update_checksums_doc(root, latest_profiles, all_profile_files):
    p = os.path.join(root, "docs", "oracles-and-checksums.md")
    if not os.path.isfile(p):
        return False
    text = _read_lf(p)
    orig = text

    for oname, entry in latest_profiles.items():
        pat = re.compile(
            rf"(\|\s*`{re.escape(oname)}`\s*\|\s*`)[^`]+(`\s*\|\s*`{entry['bits']}`\s*\|\s*`)[0-9a-fA-F]{{64}}(`\s*\|\s*)[^\s|]+(\s*\|)"
        )
        url = entry.get("upstreamUrl", "")
        if url:
            text = pat.sub(rf"\g<1>{entry['version']}\g<2>{entry['sha256']}\g<3>{url}\g<4>", text)

    def _grouped(prefix_oracle, label_desc):
        latest = [fn for fn, d in all_profile_files if d.get("oracle", "").startswith(prefix_oracle) and d.get("isLatest")]
        older = [fn for fn, d in all_profile_files if d.get("oracle", "").startswith(prefix_oracle) and not d.get("isLatest")]
        latest.sort(reverse=True)
        older.sort(reverse=True)
        parts = ", ".join(f"`{fn}`" for fn in latest)
        if older:
            parts += f" ({label_desc}), plus " + ", ".join(f"`{fn}`" for fn in older)
        return parts

    v1_line = "- " + ", ".join(f"`{fn}`" for fn, d in all_profile_files if d.get("oracle") in ("v1", "v1-x86"))
    v2_line = "- " + _grouped("v2", "latest")
    # Separate v2.0 from v2.1 explicitly
    v20_latest = sorted(fn for fn, d in all_profile_files if d.get("oracle") in ("v2", "v2-x86") and d.get("isLatest"))
    v20_older = sorted((fn for fn, d in all_profile_files if d.get("oracle") in ("v2", "v2-x86") and not d.get("isLatest")), reverse=True)
    v21_latest = sorted(fn for fn, d in all_profile_files if d.get("oracle") in ("v2.1", "v2.1-x86") and d.get("isLatest"))
    v21_older = sorted((fn for fn, d in all_profile_files if d.get("oracle") in ("v2.1", "v2.1-x86") and not d.get("isLatest")), reverse=True)
    h_files = sorted(fn for fn, d in all_profile_files if d.get("oracle") in ("h-v1", "h-v1-x86", "h-v2", "h-v2-x86"))

    v2_bullet = "- " + ", ".join(f"`{fn}`" for fn in v20_latest)
    if v20_older:
        v2_bullet += " (latest), plus " + ", ".join(f"`{fn}`" for fn in v20_older)
    v21_bullet = "- " + ", ".join(f"`{fn}`" for fn in v21_latest)
    if v21_older:
        v21_bullet += " (latest), plus " + ", ".join(f"`{fn}`" for fn in v21_older)
    h_bullet = "- " + ", ".join(f"`{fn}`" for fn in h_files)
    _ = v2_line

    block_re = re.compile(
        r"(Included verified profiles in `profiles/`:\n\n)(?:- [^\n]+\n)+",
        re.MULTILINE,
    )
    new_block = "\n".join([v1_line, v2_bullet, v21_bullet, h_bullet]) + "\n"
    text = block_re.sub(rf"\g<1>{new_block}", text, count=1)

    if text != orig:
        _write_lf(p, text)
        return True
    return False


def load_all_profile_docs(profiles_dir):
    docs = []
    if not os.path.isdir(profiles_dir):
        return docs
    for fn in sorted(os.listdir(profiles_dir)):
        if not fn.endswith(".json"):
            continue
        p = os.path.join(profiles_dir, fn)
        try:
            docs.append((fn, json.loads(_read_lf(p))))
        except (OSError, json.JSONDecodeError):
            continue
    return docs


def check_and_optionally_update(root, oracles_dir, profiles_dir, families, update=False,
                                api_base="https://api.github.com", web_base="https://github.com"):
    profiles = fo.load_profiles(profiles_dir)
    updates = []
    errors = []

    for fam in families:
        try:
            rel = fo.resolve_release_source(
                fam, profiles, api_base=api_base, web_base=web_base, pin_profiles=False
            )
        except Exception as exc:
            errors.append(f"{fam}: failed querying upstream ({exc})")
            continue

        expected_oracle = fam  # x64 slot matches family name
        pinned = profiles["latest_by_oracle"].get(expected_oracle)
        pinned_ver = (pinned or {}).get("version", "")
        rel_ver = rel.get("version", "").lstrip("vV")

        # For release-tag families (v1/v2/v2.1), compare normalized version tag.
        # For rolling branch families (h-v1/h-v2), download only in --update mode to compare SHA-256.
        if rel.get("mode") == "release":
            if pinned_ver == rel_ver:
                print(f"UP-TO-DATE [{fam}] {rel_ver}")
                continue
            print(f"NEW        [{fam}] {pinned_ver or '<none>'} -> {rel_ver} ({rel['tag']})")
            if not update:
                updates.append({"family": fam, "from": pinned_ver, "to": rel_ver, "tag": rel["tag"], "shaChanged": True})
                continue

        elif not update:
            print(f"CHECK-ONLY [{fam}] rolling branch {rel.get('tag')} ({rel.get('commit', '')[:12]})")
            continue

        dl = fo.download_family(
            fam, oracles_dir, profiles, api_base=api_base, web_base=web_base, pin_profiles=False, force=True
        )
        fam_changed = False
        for oname, info in sorted(dl["oracles"].items()):
            old = profiles["latest_by_oracle"].get(oname)
            old_sha = (old or {}).get("sha256", "")
            if info["sha256"] == old_sha:
                print(f"UNCHANGED  [{oname}] sha256={info['sha256'][:12]}...")
                continue
            fam_changed = True
            ver_label = (old or {}).get("version", rel_ver) if fam in ("h-v1", "h-v2") else rel_ver
            label = _safe_label(fam, ver_label, info["bits"])
            upstream_url = (
                f"https://github.com/{rel['repo']}/releases/tag/{rel['tag']}"
                if rel.get("mode") == "release"
                else f"https://github.com/{rel['repo']}"
            )
            meta = {
                "oracle": oname,
                "dialect": fo.FAMILIES[fam]["dialect_kind"] if fo.FAMILIES[fam]["dialect_kind"] != "v2.0" else "v2",
                "version": ver_label,
                "isLatest": True,
                "upstreamUrl": upstream_url,
            }
            prof = pp.analyze_binary(label, info["path"], meta=meta)
            out_name = f"{label}.json"
            pp.demote_existing_latest(profiles_dir, oname, out_name)
            _write_lf(os.path.join(profiles_dir, out_name), json.dumps(prof, indent=2) + "\n")
            print(f"UPDATED    [{oname}] {out_name} sha256={info['sha256'][:12]}... quirks={prof.get('quirks', [])}")
            updates.append({
                "family": fam,
                "oracle": oname,
                "from": (old or {}).get("version", ""),
                "to": ver_label,
                "tag": rel["tag"],
                "profile": out_name,
                "sha256": info["sha256"],
                "quirks": prof.get("quirks", []),
                "shaChanged": True,
            })
        if not fam_changed and rel.get("mode") == "branch":
            print(f"UP-TO-DATE [{fam}] branch matches pinned SHA-256")

    if update and updates:
        refreshed = fo.load_profiles(profiles_dir)
        all_docs = load_all_profile_docs(profiles_dir)
        update_oracles_example(root, refreshed["latest_by_oracle"])
        update_checksums_doc(root, refreshed["latest_by_oracle"], all_docs)

    return updates, errors


def format_report_md(updates):
    lines = ["## Upstream AutoHotkey Oracle Updates", ""]
    if not updates:
        lines.append("All pinned Tier-1 profiles are up to date.")
        return "\n".join(lines) + "\n"
    lines.append("| Oracle | Previous | New | Profile | SHA-256 | Quirks |")
    lines.append("|---|---|---|---|---|---|")
    for u in updates:
        oracle = u.get("oracle", u.get("family", ""))
        prof = u.get("profile", "-")
        sha = u.get("sha256", "")
        sha_disp = f"`{sha[:16]}...`" if sha else "-"
        quirks = ", ".join(f"`{q}`" for q in u.get("quirks", [])) or "-"
        lines.append(f"| `{oracle}` | `{u.get('from') or '-'}` | `{u.get('to')}` | `{prof}` | {sha_disp} | {quirks} |")
    return "\n".join(lines) + "\n"


def self_test():
    assert _safe_label("v2", "2.0.35", 64) == "ahk-v2.0.35-x64"
    assert _safe_label("v2.1", "v2.1-alpha.41", 32) == "ahk-v2.1-alpha.41-x86"
    assert _safe_label("h-v2", "2.0-H", 64) == "ahk-h-v2-x64"
    assert pp.detect_quirks("v2.1", "2.1-alpha.40") == []
    assert pp.detect_quirks("v2.1", "2.1-alpha.41") == ["moduleEntryStop"]
    assert pp.detect_quirks("v2.1", "2.1-alpha.99") == ["moduleEntryStop"]
    assert pp.detect_quirks("v2.1", "2.1-beta.1") == ["moduleEntryStop"]
    assert pp.detect_quirks("v2", "2.0.35") == []

    with tempfile.TemporaryDirectory(prefix="ahk-watch-test-") as td:
        os.makedirs(os.path.join(td, "docs"))
        ex = {
            "oracles": {
                "v2": {"path": "C:\\AutoHotkey64.exe", "sha256": "a" * 64, "version": "2.0.33"},
            }
        }
        _write_lf(os.path.join(td, "oracles.example.json"), json.dumps(ex, indent=2) + "\n")
        doc = (
            "| Oracle | Latest Version | Bits | SHA-256 | Upstream Release |\n"
            "|---|---|---|---|---|\n"
            f"| `v2` | `2.0.33` | `64` | `{'a' * 64}` | https://example/v2.0.33 |\n\n"
            "Included verified profiles in `profiles/`:\n\n"
            "- `ahk-v1.1.37.02-x64.json`\n"
            "- `ahk-v2.0.33-x64.json`\n"
            "- `ahk-v2.1-alpha.41-x64.json`\n"
            "- `ahk-h-v2-x64.json`\n"
        )
        _write_lf(os.path.join(td, "docs", "oracles-and-checksums.md"), doc)

        latest = {
            "v2": {
                "version": "2.0.35",
                "bits": 64,
                "sha256": "b" * 64,
                "upstreamUrl": "https://github.com/AutoHotkey/AutoHotkey/releases/tag/v2.0.35",
            }
        }
        all_files = [
            ("ahk-v1.1.37.02-x64.json", {"oracle": "v1", "isLatest": True}),
            ("ahk-v2.0.33-x64.json", {"oracle": "v2", "isLatest": False}),
            ("ahk-v2.0.35-x64.json", {"oracle": "v2", "isLatest": True}),
            ("ahk-v2.1-alpha.41-x64.json", {"oracle": "v2.1", "isLatest": True}),
            ("ahk-h-v2-x64.json", {"oracle": "h-v2", "isLatest": True}),
        ]
        assert update_oracles_example(td, latest)
        assert update_checksums_doc(td, latest, all_files)
        updated_ex = json.loads(_read_lf(os.path.join(td, "oracles.example.json")))
        assert updated_ex["oracles"]["v2"]["version"] == "2.0.35"
        assert updated_ex["oracles"]["v2"]["sha256"] == "b" * 64
        updated_doc = _read_lf(os.path.join(td, "docs", "oracles-and-checksums.md"))
        assert "2.0.35" in updated_doc and ("b" * 64) in updated_doc
        assert "`ahk-v2.0.35-x64.json` (latest), plus `ahk-v2.0.33-x64.json`" in updated_doc

    print("PASS  check_upstream_oracles.py self-test")
    return 0


def main(argv=None):
    ap = argparse.ArgumentParser(description="Check/update upstream AutoHotkey oracle profiles")
    ap.add_argument("--root", default=ROOT, help="Repository root directory")
    ap.add_argument("--dir", default="", help="Oracles download dir (default: <root>/oracles)")
    ap.add_argument("--profiles-dir", default="", help="Profiles dir (default: <root>/profiles)")
    ap.add_argument("--families", nargs="*", default=None, help="Families to check (default: all)")
    ap.add_argument("--update", action="store_true", help="Download new releases and regenerate Tier-1 profiles")
    ap.add_argument("--report-file", default="", help="Optional Markdown summary output file")
    ap.add_argument("--self-test", action="store_true", help="Run offline deterministic self-test")
    args = ap.parse_args(argv)

    if args.self_test:
        return self_test()

    root = os.path.abspath(args.root)
    oracles_dir = os.path.abspath(args.dir or os.path.join(root, "oracles"))
    profiles_dir = os.path.abspath(args.profiles_dir or os.path.join(root, "profiles"))
    families = fo.expand_families(args.families or ["all"])

    updates, errors = check_and_optionally_update(root, oracles_dir, profiles_dir, families, update=args.update)
    if args.report_file:
        os.makedirs(os.path.dirname(os.path.abspath(args.report_file)), exist_ok=True)
        _write_lf(args.report_file, format_report_md(updates))

    gh_out = os.environ.get("GITHUB_OUTPUT", "")
    if gh_out:
        with open(gh_out, "a", encoding="utf-8", newline="\n") as f:
            f.write(f"updates_found={'true' if updates else 'false'}\n")
            f.write(f"update_count={len(updates)}\n")

    for e in errors:
        print(f"ERROR {e}", file=sys.stderr)
    return 1 if errors and not updates else 0


if __name__ == "__main__":
    raise SystemExit(main())
