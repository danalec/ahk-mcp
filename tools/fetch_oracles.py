#!/usr/bin/env python3
"""GitHub Release downloader, organizer, & custom-install manager for ahk-mcp oracles.

Downloads and verifies official AutoHotkey releases (v1.1, v2.0, v2.1-alpha) and
HotKeyIt AutoHotkey_H distributions (h-v1, h-v2) into a predefined directory layout:

    <root>/oracles/
      v1/    AutoHotkeyU64.exe, AutoHotkeyU32.exe
      v2/    AutoHotkey64.exe, AutoHotkey32.exe
      v2.1/  AutoHotkey64.exe, AutoHotkey32.exe
      h-v1/  x64w/AutoHotkey.exe, Win32w/AutoHotkey.exe (+ AutoHotkey.dll, lib/)
      h-v2/  x64w/AutoHotkey.exe, Win32w/AutoHotkey.exe (+ AutoHotkey.dll, lib/)
      manifest.json

Also lets users point any family or individual oracle to custom local installations
while suggesting common Windows installer paths and validating PE + Tier-1 SHA-256.
"""
import argparse
import datetime
import glob
import hashlib
import http.client
import json
import os
import re
import shutil
import struct
import subprocess
import sys
import tempfile
import time
import urllib.error
import urllib.request
import zipfile

HERE = os.path.dirname(os.path.abspath(__file__))
ROOT = os.path.dirname(HERE)
PROJ_ROOT = os.path.dirname(ROOT)
DEFAULT_ORACLES_DIR = os.path.join(ROOT, "oracles")
DEFAULT_PROFILES_DIR = os.path.join(ROOT, "profiles")
DEFAULT_CONFIG_PATH = os.path.join(ROOT, "oracles.json")
HUB_EXE = os.path.join(ROOT, "bin", "ahk-mcp.exe")

FAMILIES = {
    "v1": {
        "title": "AutoHotkey v1.1 (Classic)",
        "repo": "AutoHotkey/AutoHotkey",
        "mode": "release",
        "tag_regex": r"^v1\.1\.",
        "allow_prerelease": False,
        "strip_single_root": False,
        "binaries": {
            "v1": ("AutoHotkeyU64.exe", 64),
            "v1-x86": ("AutoHotkeyU32.exe", 32),
        },
        "dialect_kind": "v1",
    },
    "v2": {
        "title": "AutoHotkey v2.0 (Stable)",
        "repo": "AutoHotkey/AutoHotkey",
        "mode": "release",
        "tag_regex": r"^v2\.0\.",
        "allow_prerelease": False,
        "strip_single_root": False,
        "binaries": {
            "v2": ("AutoHotkey64.exe", 64),
            "v2-x86": ("AutoHotkey32.exe", 32),
        },
        "dialect_kind": "v2.0",
    },
    "v2.1": {
        "title": "AutoHotkey v2.1-alpha (Alpha)",
        "repo": "AutoHotkey/AutoHotkey",
        "mode": "release",
        "tag_regex": r"^v2\.1-",
        "allow_prerelease": True,
        "strip_single_root": False,
        "binaries": {
            "v2.1": ("AutoHotkey64.exe", 64),
            "v2.1-x86": ("AutoHotkey32.exe", 32),
        },
        "dialect_kind": "v2.1",
    },
    "h-v1": {
        "title": "AutoHotkey_H v1 (HotKeyIt)",
        "repo": "HotKeyIt/ahkdll-v1-release",
        "mode": "branch",
        "default_branch": "master",
        "strip_single_root": True,
        "binaries": {
            "h-v1": (os.path.join("x64w", "AutoHotkey.exe"), 64),
            "h-v1-x86": (os.path.join("Win32w", "AutoHotkey.exe"), 32),
        },
        "dialect_kind": "h-v1",
    },
    "h-v2": {
        "title": "AutoHotkey_H v2 (HotKeyIt)",
        "repo": "HotKeyIt/ahkdll-v2-release",
        "mode": "branch",
        "default_branch": "master",
        "strip_single_root": True,
        "binaries": {
            "h-v2": (os.path.join("x64w", "AutoHotkey.exe"), 64),
            "h-v2-x86": (os.path.join("Win32w", "AutoHotkey.exe"), 32),
        },
        "dialect_kind": "h-v2",
    },
}

FAMILY_ORDER = ["v2", "v2.1", "v1", "h-v2", "h-v1"]

ORACLE_TO_FAMILY = {}
for _fam, _meta in FAMILIES.items():
    for _oname in _meta["binaries"]:
        ORACLE_TO_FAMILY[_oname] = _fam


def to_config_path(path):
    """Normalizes a path for JSON config (translates WSL /mnt/<drive>/... to <DRIVE>:\\...)."""
    ap = os.path.abspath(path)
    if os.name != "nt":
        m = re.match(r"^/mnt/([a-zA-Z])(/.*)?$", ap)
        if m:
            drv = m.group(1).upper()
            rest = (m.group(2) or "").replace("/", "\\")
            return f"{drv}:{rest or '\\'}"
    return os.path.normpath(ap)


def from_config_path(path):
    """Translates a Windows path stored in config (<DRIVE>:\\...) to a local host path on WSL/Linux."""
    if not path:
        return ""
    if os.name != "nt":
        m = re.match(r"^([a-zA-Z]):[\\/](.*)$", path.strip())
        if m:
            drv = m.group(1).lower()
            rest = m.group(2).replace("\\", "/")
            return f"/mnt/{drv}/{rest}"
    return os.path.normpath(path)


def inspect_pe(path):
    """Parses PE machine/bits, VS_FIXEDFILEINFO file version, and SHA-256 without external deps."""
    if not path or not os.path.isfile(path):
        return None
    with open(path, "rb") as f:
        data = f.read()
    if len(data) < 0x100 or data[:2] != b"MZ":
        return None
    lfanew = struct.unpack_from("<I", data, 0x3C)[0]
    if lfanew + 24 > len(data) or data[lfanew:lfanew + 4] != b"PE\x00\x00":
        return None
    machine = struct.unpack_from("<H", data, lfanew + 4)[0]
    if machine == 0x8664:
        bits = 64
    elif machine == 0x014C:
        bits = 32
    else:
        return None

    file_version = ""
    sig_pos = data.find(b"\xbd\x04\xef\xfe")
    if sig_pos != -1 and sig_pos + 16 <= len(data):
        fv_ms, fv_ls = struct.unpack_from("<II", data, sig_pos + 8)
        v1 = (fv_ms >> 16) & 0xFFFF
        v2 = fv_ms & 0xFFFF
        v3 = (fv_ls >> 16) & 0xFFFF
        v4 = fv_ls & 0xFFFF
        if v1 > 0 or v2 > 0:
            file_version = f"{v1}.{v2}.{v3}.{v4}"

    sha = hashlib.sha256(data).hexdigest().lower()
    return {
        "path": os.path.abspath(path),
        "config_path": to_config_path(path),
        "bits": bits,
        "sha256": sha,
        "size": len(data),
        "file_version": file_version,
    }


def load_profiles(profiles_dir=DEFAULT_PROFILES_DIR):
    """Loads Tier-1 JSON profiles keyed by sha256 and latest per oracle."""
    by_sha = {}
    latest_by_oracle = {}
    if not profiles_dir or not os.path.isdir(profiles_dir):
        return {"by_sha": by_sha, "latest_by_oracle": latest_by_oracle}

    for fn in sorted(os.listdir(profiles_dir)):
        if not fn.lower().endswith(".json"):
            continue
        p = os.path.join(profiles_dir, fn)
        try:
            with open(p, "r", encoding="utf-8") as f:
                doc = json.load(f)
        except (OSError, json.JSONDecodeError):
            continue
        sha = str(doc.get("sha256", "")).strip().lower()
        entry = {
            "profile": os.path.splitext(fn)[0],
            "oracle": doc.get("oracle", ""),
            "dialect": doc.get("dialect", ""),
            "version": doc.get("version", ""),
            "sha256": sha,
            "bits": int(doc.get("bits", 0) or 0),
            "isLatest": bool(doc.get("isLatest", False)),
            "upstreamUrl": doc.get("upstreamUrl", ""),
        }
        if sha:
            by_sha[sha] = entry
        if entry["isLatest"] and entry["oracle"]:
            latest_by_oracle[entry["oracle"]] = entry
    return {"by_sha": by_sha, "latest_by_oracle": latest_by_oracle}


def match_tier1_profile(pe_info, profiles, expected_oracle=None):
    if not pe_info:
        return None
    m = profiles["by_sha"].get(pe_info["sha256"])
    if not m:
        return None
    if expected_oracle and m.get("oracle") and m["oracle"] != expected_oracle:
        # Still note the match even if mapped under a custom name
        copy = dict(m)
        copy["oracle_mismatch"] = m["oracle"]
        return copy
    return m


def _github_headers():
    headers = {
        "User-Agent": "ahk-mcp-fetch-oracles/1.0",
        "Accept": "application/vnd.github+json",
        "Connection": "close",
    }
    tok = os.environ.get("GITHUB_TOKEN") or os.environ.get("GH_TOKEN") or ""
    if tok.strip():
        headers["Authorization"] = f"Bearer {tok.strip()}"
    return headers


def _http_get_json(url, timeout=20, retries=3):
    last_err = None
    for attempt in range(retries):
        req = urllib.request.Request(url, headers=_github_headers())
        try:
            with urllib.request.urlopen(req, timeout=timeout) as resp:
                return json.loads(resp.read().decode("utf-8"))
        except urllib.error.HTTPError as exc:
            if 400 <= exc.code < 500:
                raise
            last_err = exc
        except (urllib.error.URLError, http.client.HTTPException, OSError) as exc:
            last_err = exc
        if attempt + 1 < retries:
            time.sleep(0.15 * (attempt + 1))
    raise last_err


def _http_download(url, dest_file, timeout=120, retries=3):
    headers = {
        "User-Agent": "ahk-mcp-fetch-oracles/1.0",
        "Connection": "close",
    }
    last_err = None
    for attempt in range(retries):
        req = urllib.request.Request(url, headers=headers)
        try:
            with urllib.request.urlopen(req, timeout=timeout) as resp, open(dest_file, "wb") as out:
                while True:
                    chunk = resp.read(65536)
                    if not chunk:
                        break
                    out.write(chunk)
            return
        except urllib.error.HTTPError as exc:
            if 400 <= exc.code < 500:
                raise
            last_err = exc
        except (urllib.error.URLError, http.client.HTTPException, OSError) as exc:
            last_err = exc
        try:
            if os.path.exists(dest_file):
                os.unlink(dest_file)
        except OSError:
            pass
        if attempt + 1 < retries:
            time.sleep(0.15 * (attempt + 1))
    raise last_err


def resolve_release_source(family, profiles, api_base="https://api.github.com",
                           web_base="https://github.com", pin_profiles=False):
    """Resolves download URL, version/tag, and asset filename for `family`."""
    meta = FAMILIES[family]
    repo = meta["repo"]
    api_base = api_base.rstrip("/")
    web_base = web_base.rstrip("/")

    pinned_profile = profiles["latest_by_oracle"].get(family) or profiles["latest_by_oracle"].get(f"{family}-x86")
    pinned_tag = ""
    if pinned_profile and pinned_profile.get("upstreamUrl"):
        m = re.search(r"/releases/tag/([^/?#]+)$", pinned_profile["upstreamUrl"])
        if m:
            pinned_tag = m.group(1)

    if meta["mode"] == "branch":
        branch = meta.get("default_branch", "master")
        sha = ""
        try:
            repo_doc = _http_get_json(f"{api_base}/repos/{repo}")
            branch = repo_doc.get("default_branch") or branch
            commit_doc = _http_get_json(f"{api_base}/repos/{repo}/commits/{branch}")
            sha = str(commit_doc.get("sha", ""))[:12]
        except urllib.error.HTTPError as e:
            if e.code not in (403, 429):
                raise
        except OSError:
            pass
        url = f"{web_base}/{repo}/archive/refs/heads/{branch}.zip"
        return {
            "family": family,
            "repo": repo,
            "mode": "branch",
            "tag": branch,
            "version": (pinned_profile or {}).get("version", branch),
            "commit": sha,
            "asset_name": f"{branch}.zip",
            "download_url": url,
            "strip_single_root": True,
        }

    # Release zip mode (AutoHotkey/AutoHotkey)
    tag_re = re.compile(meta["tag_regex"])
    selected_release = None
    try:
        if pin_profiles and pinned_tag:
            selected_release = _http_get_json(f"{api_base}/repos/{repo}/releases/tags/{pinned_tag}")
        else:
            releases = _http_get_json(f"{api_base}/repos/{repo}/releases?per_page=30")
            for rel in releases:
                if rel.get("draft"):
                    continue
                if not meta["allow_prerelease"] and rel.get("prerelease"):
                    continue
                tag = str(rel.get("tag_name", ""))
                if tag_re.match(tag):
                    selected_release = rel
                    break
    except urllib.error.HTTPError as e:
        if e.code not in (403, 429):
            raise

    if selected_release:
        tag = str(selected_release.get("tag_name", ""))
        assets = selected_release.get("assets", [])
        zip_asset = None
        for a in assets:
            an = str(a.get("name", ""))
            if an.lower().endswith(".zip") and "_setup" not in an.lower():
                zip_asset = a
                break
        if zip_asset:
            ver = tag[1:] if tag.startswith("v") else tag
            return {
                "family": family,
                "repo": repo,
                "mode": "release",
                "tag": tag,
                "version": ver,
                "commit": "",
                "asset_name": zip_asset["name"],
                "download_url": zip_asset["browser_download_url"],
                "size": int(zip_asset.get("size", 0) or 0),
                "strip_single_root": False,
            }

    # Deterministic fallback when GitHub API is rate-limited
    if pinned_tag:
        ver = pinned_tag[1:] if pinned_tag.startswith("v") else pinned_tag
        asset_name = f"AutoHotkey_{ver}.zip"
        return {
            "family": family,
            "repo": repo,
            "mode": "release-fallback",
            "tag": pinned_tag,
            "version": ver,
            "commit": "",
            "asset_name": asset_name,
            "download_url": f"{web_base}/{repo}/releases/download/{pinned_tag}/{asset_name}",
            "strip_single_root": False,
        }

    raise RuntimeError(f"Could not resolve GitHub release zip for family '{family}' in {repo}")


MAX_ZIP_UNCOMPRESSED_BYTES = 512 * 1024 * 1024


def safe_extract_zip(zip_path, dest_dir, strip_single_root=False):
    """Safely extracts `zip_path` into `dest_dir` with Zip-Slip and zip-bomb guards."""
    dest_real = os.path.realpath(dest_dir)
    os.makedirs(dest_real, exist_ok=True)

    with zipfile.ZipFile(zip_path, "r") as zf:
        infos = zf.infolist()
        top_segments = set()
        norm_members = []
        declared_total = 0
        for info in infos:
            raw_name = info.filename
            if not raw_name:
                continue
            slash_name = raw_name.replace("\\", "/")
            if slash_name.startswith("/") or re.match(r"^[A-Za-z]:", slash_name):
                raise ValueError(f"unsafe absolute path in archive: {raw_name}")
            parts = [p for p in slash_name.split("/") if p not in ("", ".")]
            if not parts:
                continue
            if any(p == ".." for p in parts):
                raise ValueError(f"zip-slip path traversal detected: {raw_name}")
            declared_total += max(0, int(info.file_size))
            if declared_total > MAX_ZIP_UNCOMPRESSED_BYTES:
                raise ValueError(f"zip archive exceeds {MAX_ZIP_UNCOMPRESSED_BYTES} byte uncompressed limit")
            top_segments.add(parts[0])
            norm_members.append((info, parts))

        strip_prefix = None
        if strip_single_root and len(top_segments) == 1:
            only_top = next(iter(top_segments))
            # Only strip when at least one file resides beneath that folder
            if any(len(parts) > 1 for _, parts in norm_members):
                strip_prefix = only_top

        extracted = []
        actual_total = 0
        for info, parts in norm_members:
            rel_parts = parts[1:] if (strip_prefix and parts[0] == strip_prefix) else parts
            if not rel_parts:
                continue
            target = os.path.realpath(os.path.join(dest_real, *rel_parts))
            if target != dest_real and not target.startswith(dest_real + os.sep):
                raise ValueError(f"zip-slip escaped destination: {info.filename}")
            is_dir = info.is_dir() or info.filename.replace("\\", "/").endswith("/")
            if is_dir:
                os.makedirs(target, exist_ok=True)
            else:
                os.makedirs(os.path.dirname(target), exist_ok=True)
                with zf.open(info, "r") as src, open(target, "wb") as dst:
                    while True:
                        buf = src.read(65536)
                        if not buf:
                            break
                        actual_total += len(buf)
                        if actual_total > MAX_ZIP_UNCOMPRESSED_BYTES:
                            raise ValueError(f"zip archive stream exceeds {MAX_ZIP_UNCOMPRESSED_BYTES} byte limit")
                        dst.write(buf)
                extracted.append(os.path.relpath(target, dest_real))
        return extracted


def _replace_dir_atomic(stage_dir, target_dir):
    parent = os.path.dirname(os.path.abspath(target_dir))
    os.makedirs(parent, exist_ok=True)
    backup = None
    if os.path.exists(target_dir):
        backup = tempfile.mkdtemp(prefix=f".bak-{os.path.basename(target_dir)}-", dir=parent)
        shutil.rmtree(backup)
        os.replace(target_dir, backup)
    try:
        os.replace(stage_dir, target_dir)
    except Exception:
        if backup and os.path.exists(backup) and not os.path.exists(target_dir):
            os.replace(backup, target_dir)
        raise
    if backup and os.path.exists(backup):
        shutil.rmtree(backup, ignore_errors=True)


def manifest_path_for(oracles_dir):
    return os.path.join(oracles_dir, "manifest.json")


def load_manifest(oracles_dir):
    mp = manifest_path_for(oracles_dir)
    if os.path.isfile(mp):
        try:
            with open(mp, "r", encoding="utf-8") as f:
                doc = json.load(f)
                if isinstance(doc, dict):
                    return doc
        except (OSError, json.JSONDecodeError):
            pass
    return {"schema": 1, "oraclesDir": to_config_path(oracles_dir), "families": {}}


def save_manifest(oracles_dir, manifest):
    os.makedirs(oracles_dir, exist_ok=True)
    manifest["oraclesDir"] = to_config_path(oracles_dir)
    manifest["updatedAt"] = datetime.datetime.now(datetime.timezone.utc).strftime("%Y-%m-%dT%H:%M:%SZ")
    with open(manifest_path_for(oracles_dir), "w", encoding="utf-8") as f:
        json.dump(manifest, f, indent=2)
        f.write("\n")


def download_family(family, oracles_dir, profiles, api_base="https://api.github.com",
                    web_base="https://github.com", pin_profiles=False, force=False):
    """Downloads, extracts, PE-verifies, and organizes one oracle family into `<oracles_dir>/<family>/`."""
    meta = FAMILIES[family]
    rel = resolve_release_source(
        family, profiles, api_base=api_base, web_base=web_base, pin_profiles=pin_profiles
    )
    target_dir = os.path.join(oracles_dir, family)

    # Short-circuit if already installed at exact same tag/commit and all binaries valid (unless --force)
    manifest = load_manifest(oracles_dir)
    prev = manifest.get("families", {}).get(family)
    commit_ok = (
        (rel.get("mode") != "branch" and not rel.get("commit"))
        or (bool(rel.get("commit")) and prev and prev.get("commit", "") == rel.get("commit", ""))
    )
    if not force and prev and prev.get("tag") == rel["tag"] and commit_ok:
        all_ok = True
        cached_results = {}
        for oname, (rel_exe, exp_bits) in meta["binaries"].items():
            cand = os.path.join(target_dir, rel_exe)
            pe = inspect_pe(cand)
            if not pe or pe["bits"] != exp_bits:
                all_ok = False
                break
            t1 = match_tier1_profile(pe, profiles, oname)
            if pin_profiles and not t1:
                all_ok = False
                break
            cached_results[oname] = {
                "path": pe["path"],
                "config_path": pe["config_path"],
                "sha256": pe["sha256"],
                "bits": pe["bits"],
                "version": (t1 or {}).get("version") or pe["file_version"] or rel["version"],
                "tier1_match": bool(t1),
                "is_latest": bool((t1 or {}).get("isLatest", False)),
                "profile": (t1 or {}).get("profile", ""),
            }
        if all_ok:
            return {"family": family, "release": rel, "oracles": cached_results, "skipped": True}

    os.makedirs(oracles_dir, exist_ok=True)
    work = tempfile.mkdtemp(prefix=f".dl-{family}-", dir=oracles_dir)
    try:
        zip_path = os.path.join(work, "archive.zip")
        stage_dir = os.path.join(work, "extracted")
        _http_download(rel["download_url"], zip_path)
        safe_extract_zip(zip_path, stage_dir, strip_single_root=rel["strip_single_root"])

        results = {}
        for oname, (rel_exe, exp_bits) in meta["binaries"].items():
            exe_path = os.path.join(stage_dir, rel_exe)
            if not os.path.isfile(exe_path):
                raise RuntimeError(f"Expected binary '{rel_exe}' not found in {rel['asset_name']} for {family}")
            pe = inspect_pe(exe_path)
            if not pe or pe["bits"] != exp_bits:
                got_bits = pe["bits"] if pe else "non-PE"
                raise RuntimeError(
                    f"Binary '{rel_exe}' failed {exp_bits}-bit PE validation (got {got_bits})"
                )
            if pin_profiles:
                t1 = match_tier1_profile(pe, profiles, oname)
                if not t1:
                    raise RuntimeError(
                        f"Binary '{rel_exe}' ({oname}) SHA-256 {pe['sha256']} does not match any Tier-1 profile under --pin-profiles"
                    )

        _replace_dir_atomic(stage_dir, target_dir)

        for oname, (rel_exe, _) in meta["binaries"].items():
            final_exe = os.path.join(target_dir, rel_exe)
            pe = inspect_pe(final_exe)
            t1 = match_tier1_profile(pe, profiles, oname)
            results[oname] = {
                "path": pe["path"],
                "config_path": pe["config_path"],
                "sha256": pe["sha256"],
                "bits": pe["bits"],
                "version": (t1 or {}).get("version") or pe["file_version"] or rel["version"],
                "tier1_match": bool(t1),
                "is_latest": bool((t1 or {}).get("isLatest", False)),
                "profile": (t1 or {}).get("profile", ""),
            }

        manifest.setdefault("families", {})[family] = {
            "repo": rel["repo"],
            "mode": rel["mode"],
            "tag": rel["tag"],
            "version": rel["version"],
            "commit": rel.get("commit", ""),
            "downloadUrl": rel["download_url"],
            "dir": to_config_path(target_dir),
            "binaries": {
                oname: {
                    "relPath": meta["binaries"][oname][0].replace("\\", "/"),
                    "path": info["config_path"],
                    "sha256": info["sha256"],
                    "bits": info["bits"],
                    "version": info["version"],
                    "tier1Match": info["tier1_match"],
                    "profile": info["profile"],
                }
                for oname, info in results.items()
            },
        }
        save_manifest(oracles_dir, manifest)
        return {"family": family, "release": rel, "oracles": results, "skipped": False}
    finally:
        shutil.rmtree(work, ignore_errors=True)


def _classify_v2_dir(exe_path, profiles):
    """Distinguishes 2.0.x vs 2.1-alpha inside shared Program Files\\AutoHotkey\\v2 dirs."""
    pe = inspect_pe(exe_path)
    if not pe:
        return None, None
    t1 = match_tier1_profile(pe, profiles)
    if t1:
        ver = t1.get("version", "")
        if t1.get("dialect") == "v2.1" or ver.startswith("2.1"):
            return "v2.1", pe
        if t1.get("dialect") == "v2" or ver.startswith("2.0"):
            return "v2", pe
    fv = pe.get("file_version", "")
    if fv.startswith("2.1"):
        return "v2.1", pe
    if fv.startswith("2.0"):
        return "v2", pe
    return "v2", pe


def _common_candidate_dirs(family, oracles_dir, project_root):
    """Returns `(label, pattern_or_dir)` pairs covering organized + common Windows installers."""
    local_app = os.environ.get("LOCALAPPDATA", "")
    prog_files = os.environ.get("ProgramFiles", r"C:\Program Files")
    prog_x86 = os.environ.get("ProgramFiles(x86)", r"C:\Program Files (x86)")
    user_prof = os.environ.get("USERPROFILE", os.path.expanduser("~"))
    prog_data = os.environ.get("ProgramData", r"C:\ProgramData")

    cands = [
        ("organized", os.path.join(oracles_dir, family)),
    ]
    if family == "v2":
        cands.extend([
            ("installer (system)", os.path.join(prog_files, "AutoHotkey", "v2")),
            ("installer (per-user)", os.path.join(local_app, "Programs", "AutoHotkey", "v2") if local_app else ""),
            ("installer (legacy v2.0*)", os.path.join(prog_files, "AutoHotkey", "v2.0*")),
            ("scoop", os.path.join(user_prof, "scoop", "apps", "autohotkey", "current", "v2")),
            ("chocolatey", os.path.join(prog_data, "chocolatey", "lib", "autohotkey.portable", "tools", "v2")),
            ("project refs", os.path.join(project_root, "refs", "AutoHotkey-2.0*")),
        ])
    elif family == "v2.1":
        cands.extend([
            ("installer (v2.1*)", os.path.join(prog_files, "AutoHotkey", "v2.1*")),
            ("installer (shared v2)", os.path.join(prog_files, "AutoHotkey", "v2")),
            ("installer (per-user v2.1*)", os.path.join(local_app, "Programs", "AutoHotkey", "v2.1*") if local_app else ""),
            ("installer (per-user v2)", os.path.join(local_app, "Programs", "AutoHotkey", "v2") if local_app else ""),
            ("project refs", os.path.join(project_root, "refs", "ahk-v2.1-alpha*")),
            ("project refs extracted", os.path.join(project_root, "refs", "ahk-v2.1-alpha*", "extracted")),
        ])
    elif family == "v1":
        cands.extend([
            ("installer (v1.1.*)", os.path.join(prog_files, "AutoHotkey", "v1.1.*")),
            ("installer (Program Files)", os.path.join(prog_files, "AutoHotkey")),
            ("installer (x86)", os.path.join(prog_x86, "AutoHotkey")),
            ("installer (per-user)", os.path.join(local_app, "Programs", "AutoHotkey", "v1.1.*") if local_app else ""),
            ("scoop", os.path.join(user_prof, "scoop", "apps", "autohotkey1.1", "current")),
            ("project refs", os.path.join(project_root, "refs", "ahk-v1*")),
        ])
    elif family == "h-v1":
        cands.extend([
            ("custom AutoHotkey_H", os.path.join(prog_files, "AutoHotkey_H", "v1")),
            ("custom C:\\AutoHotkey_H", r"C:\AutoHotkey_H\v1"),
            ("custom AutoHotkey_H root", os.path.join(prog_files, "AutoHotkey_H")),
            ("project ahkdll-v1-release", os.path.join(project_root, "ahkdll-v1-release")),
        ])
    elif family == "h-v2":
        cands.extend([
            ("custom AutoHotkey_H", os.path.join(prog_files, "AutoHotkey_H", "v2")),
            ("custom C:\\AutoHotkey_H", r"C:\AutoHotkey_H\v2"),
            ("custom AutoHotkey_H root", os.path.join(prog_files, "AutoHotkey_H")),
            ("project ahkdll-v2-release", os.path.join(project_root, "ahkdll-v2-release")),
        ])
    return [(lbl, pat) for lbl, pat in cands if pat]


def _resolve_family_exes_in_dir(family, directory, profiles=None, strict_v2_branch=False):
    meta = FAMILIES[family]
    found = {}
    for oname, (rel_exe, exp_bits) in meta["binaries"].items():
        p = os.path.join(directory, rel_exe)
        if not os.path.isfile(p):
            # Also try flat filename directly inside custom directory (e.g. user points right at x64w/)
            alt = os.path.join(directory, os.path.basename(rel_exe))
            if os.path.isfile(alt):
                p = alt
        if not os.path.isfile(p):
            continue
        pe = inspect_pe(p)
        if not pe or pe["bits"] != exp_bits:
            continue
        if strict_v2_branch and family in ("v2", "v2.1") and profiles is not None:
            branch, _ = _classify_v2_dir(p, profiles)
            if branch != family:
                continue
        t1 = match_tier1_profile(pe, profiles, oname) if profiles else None
        pe["tier1_match"] = bool(t1)
        pe["is_latest"] = bool((t1 or {}).get("isLatest", False))
        pe["profile"] = (t1 or {}).get("profile", "")
        pe["version"] = (t1 or {}).get("version") or pe.get("file_version", "")
        found[oname] = pe
    return found


def suggest_common_paths(family, oracles_dir=DEFAULT_ORACLES_DIR, profiles=None, project_root=PROJ_ROOT):
    """Returns suggested installer & custom paths for `family`, annotating any existing binaries found."""
    if profiles is None:
        profiles = load_profiles()
    suggestions = []
    seen = set()

    for label, pattern in _common_candidate_dirs(family, oracles_dir, project_root):
        expanded = sorted(glob.glob(pattern)) if any(ch in pattern for ch in "*?[") else [pattern]
        if not expanded:
            expanded = [pattern]
        for d in expanded:
            norm_key = to_config_path(d).lower()
            if norm_key in seen:
                continue
            seen.add(norm_key)
            strict_v2 = ("shared" in label or os.path.basename(d.rstrip("\\/")).lower() == "v2")
            exes = _resolve_family_exes_in_dir(
                family, d, profiles=profiles, strict_v2_branch=(strict_v2 and family in ("v2", "v2.1"))
            ) if os.path.isdir(d) else {}
            suggestions.append({
                "label": label,
                "dir": to_config_path(d),
                "dirExists": os.path.isdir(d),
                "exists": bool(exes),
                "oracles": exes,
            })
    return suggestions


def apply_custom_use(specs, profiles, oracles_dir=DEFAULT_ORACLES_DIR, rust_ahk=None):
    """Validates `--use <target>=<path>` specs and returns `(oracle_updates, rust_path)`."""
    updates = {}
    resolved_rust = None

    if rust_ahk:
        cand = rust_ahk
        if os.path.isdir(cand):
            rel_ahk = os.path.join(cand, "target", "release", "ahk.exe")
            flat_ahk = os.path.join(cand, "ahk.exe")
            cand = rel_ahk if os.path.isfile(rel_ahk) else flat_ahk
        pe = inspect_pe(cand)
        if not pe:
            raise ValueError(f"rust_ahk is not a valid PE binary: {rust_ahk}")
        resolved_rust = pe["config_path"]

    if not specs and not rust_ahk:
        raise ValueError("specify at least one <family|oracle>=<path> mapping or --rust-ahk <path>")

    for raw in specs:
        if "=" not in raw:
            raise ValueError(f"invalid --use spec '{raw}': expected <family|oracle>=<path>")
        target, raw_path = raw.split("=", 1)
        target = target.strip().lower()
        path = os.path.expanduser(raw_path.strip().strip('"'))
        if not path:
            raise ValueError(f"empty path in --use spec '{raw}'")

        if target in ("rust", "rust-ahk", "rustahk"):
            cand = path
            if os.path.isdir(cand):
                rel_ahk = os.path.join(cand, "target", "release", "ahk.exe")
                flat_ahk = os.path.join(cand, "ahk.exe")
                cand = rel_ahk if os.path.isfile(rel_ahk) else flat_ahk
            pe = inspect_pe(cand)
            if not pe:
                raise ValueError(f"rust_ahk is not a valid PE binary: {path}")
            resolved_rust = pe["config_path"]
            continue

        if target in FAMILIES:
            fam = target
            if os.path.isdir(path):
                found = _resolve_family_exes_in_dir(fam, path, profiles=profiles, strict_v2_branch=False)
                if not found:
                    expected = ", ".join(rel for rel, _ in FAMILIES[fam]["binaries"].values())
                    raise ValueError(f"no valid {fam} executables found in directory '{path}' (expected {expected})")
                updates.update(found)
            elif os.path.isfile(path):
                pe = inspect_pe(path)
                if not pe:
                    raise ValueError(f"'{path}' is not a valid x64/x86 PE executable")
                # Pick the x64 or x86 oracle slot matching PE architecture
                matched_name = None
                for oname, (_, exp_bits) in FAMILIES[fam]["binaries"].items():
                    if pe["bits"] == exp_bits:
                        matched_name = oname
                        break
                if not matched_name:
                    raise ValueError(f"binary '{path}' ({pe['bits']}-bit) does not match any {fam} architecture")
                t1 = match_tier1_profile(pe, profiles, matched_name)
                pe["tier1_match"] = bool(t1)
                pe["is_latest"] = bool((t1 or {}).get("isLatest", False))
                pe["profile"] = (t1 or {}).get("profile", "")
                pe["version"] = (t1 or {}).get("version") or pe.get("file_version", "")
                updates[matched_name] = pe
            else:
                raise ValueError(f"custom path not found for '{target}': {path}")
        elif target in ORACLE_TO_FAMILY:
            fam = ORACLE_TO_FAMILY[target]
            rel_exe, exp_bits = FAMILIES[fam]["binaries"][target]
            cand = path
            if os.path.isdir(cand):
                p1 = os.path.join(cand, rel_exe)
                p2 = os.path.join(cand, os.path.basename(rel_exe))
                cand = p1 if os.path.isfile(p1) else p2
            if not os.path.isfile(cand):
                raise ValueError(f"oracle binary not found for '{target}': {path}")
            pe = inspect_pe(cand)
            if not pe:
                raise ValueError(f"'{cand}' is not a valid x64/x86 PE executable")
            if pe["bits"] != exp_bits:
                raise ValueError(
                    f"architecture mismatch for '{target}': expected {exp_bits}-bit, got {pe['bits']}-bit ({cand})"
                )
            t1 = match_tier1_profile(pe, profiles, target)
            pe["tier1_match"] = bool(t1)
            pe["is_latest"] = bool((t1 or {}).get("isLatest", False))
            pe["profile"] = (t1 or {}).get("profile", "")
            pe["version"] = (t1 or {}).get("version") or pe.get("file_version", "")
            updates[target] = pe
        else:
            raise ValueError(
                f"unknown target '{target}': expected family ({', '.join(FAMILY_ORDER)}) or oracle ({', '.join(sorted(ORACLE_TO_FAMILY))}) or 'rust'"
            )

    return updates, resolved_rust


def load_config(config_path):
    if config_path and os.path.isfile(config_path):
        with open(config_path, "r", encoding="utf-8") as f:
            doc = json.load(f)
            if isinstance(doc, dict):
                return doc
    return {}


def update_oracles_config(config_path, oracle_updates, rust_ahk=None):
    """Merges `oracle_updates` into `oracles.json` while preserving all unrelated config keys."""
    doc = load_config(config_path)
    oracles_map = doc.get("oracles")
    if not isinstance(oracles_map, dict):
        oracles_map = {}

    for oname, info in oracle_updates.items():
        entry = {"path": info["config_path"]}
        if info.get("sha256"):
            entry["sha256"] = info["sha256"]
        if info.get("version"):
            entry["version"] = info["version"]
        oracles_map[oname] = entry

    doc["oracles"] = oracles_map
    if rust_ahk is not None:
        doc["rustAhk"] = rust_ahk

    parent = os.path.dirname(os.path.abspath(config_path))
    if parent:
        os.makedirs(parent, exist_ok=True)
    with open(config_path, "w", encoding="utf-8") as f:
        json.dump(doc, f, indent=2)
        f.write("\n")
    return doc


def run_smoke_check(config_path, hub_exe=HUB_EXE, target_oracles=None):
    """Verifies live injection & syntax-check parity through `ahk-mcp.exe`."""
    if not os.path.isfile(hub_exe):
        return {"ok": False, "error": f"ahk-mcp.exe not found: {hub_exe}"}

    proc = subprocess.Popen(
        [hub_exe, "--config", to_config_path(config_path)],
        stdin=subprocess.PIPE,
        stdout=subprocess.PIPE,
        stderr=subprocess.DEVNULL,
    )
    rid = 1

    def call_tool(name, arguments=None):
        nonlocal rid
        req = {
            "jsonrpc": "2.0",
            "id": rid,
            "method": "tools/call",
            "params": {"name": name, "arguments": arguments or {}},
        }
        rid += 1
        proc.stdin.write((json.dumps(req) + "\n").encode("utf-8"))
        proc.stdin.flush()
        line = proc.stdout.readline().decode("utf-8", "replace").strip()
        if not line:
            raise RuntimeError("ahk-mcp closed stdout unexpectedly during smoke check")
        doc = json.loads(line)
        return json.loads(doc["result"]["content"][0]["text"])

    try:
        ver = call_tool("version")
        oracles = ver.get("oracles", {})
        check_names = target_oracles or [n for n in sorted(oracles.keys()) if n in ORACLE_TO_FAMILY]
        results = {}
        failures = 0
        for name in check_names:
            fam = ORACLE_TO_FAMILY.get(name, "")
            is_v1 = fam in ("v1", "h-v1")
            src = '#NoTrayIcon\nFileAppend, smoke-ok, *\n' if is_v1 else '#NoTrayIcon\nFileAppend("smoke-ok", "*")\n'
            r = call_tool("run", {"source": src, "interpreter": name, "timeout_ms": 15000})
            ok = bool(r.get("ok")) and r.get("output") == "smoke-ok" and r.get("desktopLeaks") == 0
            if not ok:
                failures += 1
            o_meta = oracles.get(name, {})
            results[name] = {
                "ok": ok,
                "checksumMatched": o_meta.get("checksumMatched", False),
                "isLatestChecksum": o_meta.get("isLatestChecksum", False),
                "profile": o_meta.get("profile", ""),
                "output": r.get("output", ""),
                "desktopLeaks": r.get("desktopLeaks", -1),
                "error": r.get("error", ""),
            }
        return {"ok": failures == 0, "failures": failures, "oracles": results}
    finally:
        try:
            proc.stdin.close()
        except OSError:
            pass
        try:
            proc.wait(timeout=10)
        except subprocess.TimeoutExpired:
            proc.kill()


def expand_families(names):
    if not names or any(n.lower() == "all" for n in names):
        return list(FAMILY_ORDER)
    out = []
    seen = set()
    for n in names:
        key = n.strip().lower()
        if key not in FAMILIES:
            raise ValueError(f"unknown family '{n}' (expected one of: all, {', '.join(FAMILY_ORDER)})")
        if key not in seen:
            seen.add(key)
            out.append(key)
    return out


def cmd_list(args, profiles):
    cfg = load_config(args.config)
    cfg_oracles = cfg.get("oracles", {}) if isinstance(cfg.get("oracles"), dict) else {}
    print(f"Oracles dir : {to_config_path(args.dir)}")
    print(f"Config JSON : {to_config_path(args.config)}")
    print(f"Profiles    : {len(profiles['by_sha'])} checksum entries")
    print()

    for fam in FAMILY_ORDER:
        meta = FAMILIES[fam]
        rel_info = ""
        if not args.offline:
            try:
                rel = resolve_release_source(
                    fam, profiles, api_base=args.github_api_base, web_base=args.github_web_base,
                    pin_profiles=args.pin_profiles
                )
                extra = f" ({rel['commit']})" if rel.get("commit") else ""
                rel_info = f"GitHub: {rel['tag']}{extra} -> {rel['asset_name']}"
            except Exception as e:
                rel_info = f"GitHub: unavailable ({e})"
        else:
            p = profiles["latest_by_oracle"].get(fam)
            rel_info = f"Pinned profile: {p['version']}" if p else "Offline"

        print(f"[{fam}] {meta['title']}  |  {rel_info}")
        for oname, (rel_exe, exp_bits) in meta["binaries"].items():
            org_path = os.path.join(args.dir, fam, rel_exe)
            cfg_entry = cfg_oracles.get(oname, {})
            cfg_path = from_config_path(cfg_entry.get("path", "")) if isinstance(cfg_entry, dict) else ""
            active_path = cfg_path or (org_path if os.path.isfile(org_path) else "")
            pe = inspect_pe(active_path) if active_path else None
            if pe and pe["bits"] == exp_bits:
                t1 = match_tier1_profile(pe, profiles, oname)
                tier = f"Tier-1 ({t1['profile']})" if t1 else "Tier-2 (runtime offsets)"
                norm_active = to_config_path(active_path).lower()
                norm_dir = to_config_path(args.dir).rstrip("\\/").lower() + "\\"
                is_org = norm_active.startswith(norm_dir)
                src_lbl = "organized" if is_org else "custom"
                print(f"  - {oname:8s}: OK [{src_lbl}, {pe['bits']}-bit, {tier}] -> {to_config_path(active_path)}")
            else:
                print(f"  - {oname:8s}: missing (organized target: {to_config_path(org_path)})")


def cmd_suggest(args, profiles):
    print("Suggested common installation locations (ordered by priority):")
    print()
    for fam in FAMILY_ORDER:
        print(f"[{fam}] {FAMILIES[fam]['title']}")
        sugs = suggest_common_paths(fam, oracles_dir=args.dir, profiles=profiles)
        for s in sugs:
            mark = "FOUND" if s["exists"] else ("dir  " if s["dirExists"] else "     ")
            details = ""
            if s["oracles"]:
                parts = []
                for oname, pe in sorted(s["oracles"].items()):
                    tag = "Tier-1" if pe.get("tier1_match") else "Tier-2"
                    ver = pe.get("version") or "?"
                    parts.append(f"{oname}:{ver}/{tag}")
                details = "  [" + ", ".join(parts) + "]"
            print(f"  {mark}  ({s['label']}) {s['dir']}{details}")
        print()


def cmd_download(args, profiles):
    families = expand_families(args.families)
    all_updates = {}
    for fam in families:
        res = download_family(
            fam, args.dir, profiles,
            api_base=args.github_api_base,
            web_base=args.github_web_base,
            pin_profiles=args.pin_profiles,
            force=args.force,
        )
        rel = res["release"]
        status = "CACHED" if res["skipped"] else "DOWNLOADED"
        print(f"{status:10s} [{fam}] {rel['tag']} ({rel['asset_name']}) -> {to_config_path(os.path.join(args.dir, fam))}")
        for oname, info in res["oracles"].items():
            tier = f"Tier-1:{info['profile']}" if info["tier1_match"] else "Tier-2"
            print(f"  {oname:8s} ({info['bits']}-bit, {tier}) sha256={info['sha256'][:16]}... -> {info['config_path']}")
            all_updates[oname] = info

    if not args.no_write_config:
        update_oracles_config(args.config, all_updates)
        print(f"Updated config: {to_config_path(args.config)}")

    if args.verify or args.smoke:
        return cmd_verify(args, profiles)
    return 0


def cmd_use(args, profiles):
    updates, rust_path = apply_custom_use(
        args.specs, profiles, oracles_dir=args.dir, rust_ahk=args.rust_ahk
    )
    for oname, info in sorted(updates.items()):
        tier = f"Tier-1:{info['profile']}" if info.get("tier1_match") else "Tier-2"
        print(f"LINKED {oname:8s} ({info['bits']}-bit, {tier}) -> {info['config_path']}")
    if rust_path:
        print(f"LINKED rustAhk  -> {rust_path}")
    if not args.no_write_config:
        update_oracles_config(args.config, updates, rust_ahk=rust_path)
        print(f"Updated config: {to_config_path(args.config)}")
    if args.verify or args.smoke:
        return cmd_verify(args, profiles)
    return 0


def cmd_verify(args, profiles):
    cfg = load_config(args.config)
    cfg_oracles = cfg.get("oracles", {}) if isinstance(cfg.get("oracles"), dict) else {}
    failures = 0
    checked = 0

    for fam in FAMILY_ORDER:
        for oname, (rel_exe, exp_bits) in FAMILIES[fam]["binaries"].items():
            org_path = os.path.join(args.dir, fam, rel_exe)
            cfg_entry = cfg_oracles.get(oname, {})
            path = (from_config_path(cfg_entry.get("path", "")) if isinstance(cfg_entry, dict) else "") or (
                org_path if os.path.isfile(org_path) else ""
            )
            if not path:
                continue
            checked += 1
            pe = inspect_pe(path)
            if not pe or pe["bits"] != exp_bits:
                failures += 1
                print(f"FAIL  {oname:8s}: invalid or missing {exp_bits}-bit PE at {path}")
                continue
            t1 = match_tier1_profile(pe, profiles, oname)
            expected_sha = str(cfg_entry.get("sha256", "")).lower() if isinstance(cfg_entry, dict) else ""
            sha_ok = (not expected_sha) or (pe["sha256"] == expected_sha)
            if not sha_ok:
                failures += 1
                print(f"FAIL  {oname:8s}: sha256 mismatch vs config (actual={pe['sha256']})")
                continue
            tier = f"Tier-1:{t1['profile']}" if t1 else "Tier-2"
            print(f"PASS  {oname:8s} [{pe['bits']}-bit, {tier}] {pe['config_path']}")

    if checked == 0:
        print("WARN  No oracles found to verify. Run `download all` or `use <family>=<path>` first.")
        failures += 1

    if args.smoke and failures == 0:
        print(f"Running live ahk-mcp.exe injection smoke check via {to_config_path(args.config)}...")
        sm = run_smoke_check(args.config, hub_exe=args.hub_exe)
        for oname, sr in sorted(sm.get("oracles", {}).items()):
            tag = "PASS" if sr["ok"] else "FAIL"
            print(f"{tag}  inject+run {oname:8s}: output={sr['output']!r} leaks={sr['desktopLeaks']} shaMatch={sr['checksumMatched']}")
        if not sm.get("ok"):
            failures += sm.get("failures", 1) or 1
            if sm.get("error"):
                print(f"FAIL  smoke: {sm['error']}")

    return 1 if failures else 0


def cmd_interactive(args, profiles):
    print("=== ahk-mcp Oracle Manager (Interactive) ===")
    print(f"Organized target root : {to_config_path(args.dir)}")
    print(f"Config output         : {to_config_path(args.config)}")
    print()

    selected_updates = {}
    for fam in FAMILY_ORDER:
        meta = FAMILIES[fam]
        print(f"--- [{fam}] {meta['title']} ---")
        sugs = suggest_common_paths(fam, oracles_dir=args.dir, profiles=profiles)
        found_sugs = [s for s in sugs if s["exists"]]

        print("  [1] Download latest release from GitHub into organized dir")
        idx_map = {}
        next_idx = 2
        for s in found_sugs:
            idx_map[str(next_idx)] = s
            found_str = ", ".join(sorted(s["oracles"].keys()))
            print(f"  [{next_idx}] Use detected ({s['label']}): {s['dir']} [{found_str}]")
            next_idx += 1
        print("  [c] Enter custom path (or list common installer suggestions)")
        print("  [s] Skip / keep current config")

        choice = input(f"Select option for {fam} [s]: ").strip().lower() or "s"
        if choice == "1":
            res = download_family(
                fam, args.dir, profiles,
                api_base=args.github_api_base, web_base=args.github_web_base,
                pin_profiles=args.pin_profiles, force=args.force,
            )
            selected_updates.update(res["oracles"])
            print(f"  -> Installed {fam} into {to_config_path(os.path.join(args.dir, fam))}")
        elif choice in idx_map:
            selected_updates.update(idx_map[choice]["oracles"])
            print(f"  -> Selected {idx_map[choice]['dir']}")
        elif choice == "c":
            print("  Common paths for this dialect:")
            for s in sugs:
                mark = "*" if s["exists"] else " "
                print(f"   {mark} {s['dir']}  ({s['label']})")
            custom = input(f"  Enter folder or .exe path for {fam}: ").strip().strip('"')
            if custom:
                try:
                    upd, _ = apply_custom_use([f"{fam}={custom}"], profiles, oracles_dir=args.dir)
                    selected_updates.update(upd)
                    for k, v in upd.items():
                        print(f"  -> Mapped {k} -> {v['config_path']}")
                except ValueError as e:
                    print(f"  ERROR: {e}")

    if selected_updates and not args.no_write_config:
        update_oracles_config(args.config, selected_updates)
        print(f"\nSaved configuration to {to_config_path(args.config)}")
    return 0


def _add_common_flags(target, suppress_defaults=False):
    def opt(*names, **kw):
        if suppress_defaults:
            kw["default"] = argparse.SUPPRESS
        target.add_argument(*names, **kw)

    opt("--dir", default=DEFAULT_ORACLES_DIR, help="Organized oracles root directory (default: ahk-mcp/oracles)")
    opt("--config", default=DEFAULT_CONFIG_PATH, help="Target oracles.json config path")
    opt("--profiles-dir", default=DEFAULT_PROFILES_DIR, help="Tier-1 profiles directory")
    opt("--hub-exe", default=HUB_EXE, help="Path to ahk-mcp.exe for --smoke verification")
    opt("--github-api-base", default="https://api.github.com", help="GitHub API base URL")
    opt("--github-web-base", default="https://github.com", help="GitHub web base URL")
    opt("--pin-profiles", action="store_true", default=False, help="Pin releases to versions verified by profiles/*.json")
    opt("--no-write-config", action="store_true", default=False, help="Do not update oracles.json")


def build_parser():
    p = argparse.ArgumentParser(
        description="Download, organize, suggest, and configure AutoHotkey oracle binaries for ahk-mcp."
    )
    _add_common_flags(p, suppress_defaults=False)

    common_sub = argparse.ArgumentParser(add_help=False)
    _add_common_flags(common_sub, suppress_defaults=True)

    sub = p.add_subparsers(dest="cmd")

    sp_list = sub.add_parser("list", parents=[common_sub], help="Show GitHub release tags and current local/organized status")
    sp_list.add_argument("--offline", action="store_true", help="Skip GitHub API queries")

    sub.add_parser("suggest", parents=[common_sub], help="Show common Windows installer paths and detected local installations")

    sp_dl = sub.add_parser("download", parents=[common_sub], help="Download and extract release archives into organized oracles/<family>/")
    sp_dl.add_argument("families", nargs="*", default=["all"], help="Families: all, v1, v2, v2.1, h-v1, h-v2")
    sp_dl.add_argument("--force", action="store_true", help="Re-download even if matching version is cached")
    sp_dl.add_argument("--verify", action="store_true", help="Verify PE/checksums after download")
    sp_dl.add_argument("--smoke", action="store_true", help="Run live ahk-mcp.exe injection+run smoke test")

    sp_use = sub.add_parser("use", parents=[common_sub], help="Point families or individual oracles to custom local directories/.exe paths")
    sp_use.add_argument("specs", nargs="*", default=[], help="Mappings like v2='C:\\Program Files\\AutoHotkey\\v2' or v1='C:\\...\\AutoHotkeyU64.exe'")
    sp_use.add_argument("--rust-ahk", default=None, help="Optional custom Rust ahk.exe path")
    sp_use.add_argument("--verify", action="store_true", help="Verify configured binaries")
    sp_use.add_argument("--smoke", action="store_true", help="Run live ahk-mcp.exe injection+run smoke test")

    sp_int = sub.add_parser("interactive", parents=[common_sub], help="Guided interactive setup choosing GitHub downloads vs custom installs")
    sp_int.add_argument("--force", action="store_true", help="Force re-download on GitHub choice")

    sp_ver = sub.add_parser("verify", parents=[common_sub], help="Verify PE structure, Tier-1 SHA-256 matches, and optional live MCP injection")
    sp_ver.add_argument("--smoke", action="store_true", help="Launch ahk-mcp.exe to test live injection across configured oracles")

    return p


def main(argv=None):
    parser = build_parser()
    args = parser.parse_args(argv)
    profiles = load_profiles(args.profiles_dir)

    if args.cmd == "list":
        return cmd_list(args, profiles)
    if args.cmd == "suggest":
        return cmd_suggest(args, profiles)
    if args.cmd == "download":
        return cmd_download(args, profiles)
    if args.cmd == "use":
        return cmd_use(args, profiles)
    if args.cmd == "interactive":
        return cmd_interactive(args, profiles)
    if args.cmd == "verify":
        return cmd_verify(args, profiles)

    # Default behavior with no subcommand: interactive if TTY, else list --offline
    if sys.stdin.isatty() and sys.stdout.isatty():
        args.force = False
        return cmd_interactive(args, profiles)
    args.offline = True
    return cmd_list(args, profiles)


if __name__ == "__main__":
    try:
        sys.exit(main())
    except (ValueError, RuntimeError, urllib.error.URLError) as exc:
        print(f"ERROR: {exc}", file=sys.stderr)
        sys.exit(1)
