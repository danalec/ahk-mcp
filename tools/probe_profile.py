# SPDX-License-Identifier: AGPL-3.0-only
"""Clean-room PE & XRef profiler for unmodified AutoHotkey binaries.

Generates verified Tier-1 JSON profiles in `profiles/` using static PE/.rdata/.text
XRef discovery (no AutoHotkey source code or binaries copied/redistributed).

Usage:
  python tools/probe_profile.py
  python tools/probe_profile.py --binary ahk-v2.0.33-x64=C:\\path\\AutoHotkey64.exe
  python tools/probe_profile.py --verify C:\\path\\AutoHotkey64.exe
"""
import argparse
import hashlib
import json
import os
import re
import struct

HERE = os.path.dirname(os.path.abspath(__file__))
ROOT = os.path.dirname(HERE)
PROFILES_DIR = os.path.join(ROOT, "profiles")

GPL_RUNTIME_NOTE = "GPL-2.0-only (not redistributed; user-supplied binary)"

KNOWN_META = {
    "ahk-v1.1.37.02-x64": {
        "oracle": "v1",
        "dialect": "v1",
        "version": "1.1.37.02",
        "isLatest": True,
        "upstreamUrl": "https://github.com/AutoHotkey/AutoHotkey/releases/tag/v1.1.37.02",
    },
    "ahk-v1.1.37.02-x86": {
        "oracle": "v1-x86",
        "dialect": "v1",
        "version": "1.1.37.02",
        "isLatest": True,
        "upstreamUrl": "https://github.com/AutoHotkey/AutoHotkey/releases/tag/v1.1.37.02",
    },
    "ahk-v2.0.35-x64": {
        "oracle": "v2",
        "dialect": "v2",
        "version": "2.0.35",
        "isLatest": True,
        "upstreamUrl": "https://github.com/AutoHotkey/AutoHotkey/releases/tag/v2.0.35",
    },
    "ahk-v2.0.35-x86": {
        "oracle": "v2-x86",
        "dialect": "v2",
        "version": "2.0.35",
        "isLatest": True,
        "upstreamUrl": "https://github.com/AutoHotkey/AutoHotkey/releases/tag/v2.0.35",
    },
    "ahk-v2.0.33-x64": {
        "oracle": "v2",
        "dialect": "v2",
        "version": "2.0.33",
        "isLatest": False,
        "upstreamUrl": "https://github.com/AutoHotkey/AutoHotkey/releases/tag/v2.0.33",
    },
    "ahk-v2.0.33-x86": {
        "oracle": "v2-x86",
        "dialect": "v2",
        "version": "2.0.33",
        "isLatest": False,
        "upstreamUrl": "https://github.com/AutoHotkey/AutoHotkey/releases/tag/v2.0.33",
    },
    "ahk-v2.1-alpha.41-x64": {
        "oracle": "v2.1",
        "dialect": "v2.1",
        "version": "2.1-alpha.41",
        "isLatest": True,
        "upstreamUrl": "https://github.com/AutoHotkey/AutoHotkey/releases/tag/v2.1-alpha.41",
    },
    "ahk-v2.1-alpha.41-x86": {
        "oracle": "v2.1-x86",
        "dialect": "v2.1",
        "version": "2.1-alpha.41",
        "isLatest": True,
        "upstreamUrl": "https://github.com/AutoHotkey/AutoHotkey/releases/tag/v2.1-alpha.41",
    },
    "ahk-v2.1-alpha.40-x64": {
        "oracle": "v2.1",
        "dialect": "v2.1",
        "version": "2.1-alpha.40",
        "isLatest": False,
        "upstreamUrl": "https://github.com/AutoHotkey/AutoHotkey/releases/tag/v2.1-alpha.40",
    },
    "ahk-v2.1-alpha.40-x86": {
        "oracle": "v2.1-x86",
        "dialect": "v2.1",
        "version": "2.1-alpha.40",
        "isLatest": False,
        "upstreamUrl": "https://github.com/AutoHotkey/AutoHotkey/releases/tag/v2.1-alpha.40",
    },
    "ahk-v2.1-alpha.39-x64": {
        "oracle": "v2.1",
        "dialect": "v2.1",
        "version": "2.1-alpha.39",
        "isLatest": False,
        "upstreamUrl": "https://github.com/AutoHotkey/AutoHotkey/releases/tag/v2.1-alpha.39",
    },
    "ahk-v2.1-alpha.39-x86": {
        "oracle": "v2.1-x86",
        "dialect": "v2.1",
        "version": "2.1-alpha.39",
        "isLatest": False,
        "upstreamUrl": "https://github.com/AutoHotkey/AutoHotkey/releases/tag/v2.1-alpha.39",
    },
    "ahk-h-v1-x64": {
        "oracle": "h-v1",
        "dialect": "h-v1",
        "version": "1.1.37.02-H",
        "isLatest": True,
        "upstreamUrl": "https://github.com/HotKeyIt/ahkdll-v1-release",
    },
    "ahk-h-v1-x86": {
        "oracle": "h-v1-x86",
        "dialect": "h-v1",
        "version": "1.1.37.02-H",
        "isLatest": True,
        "upstreamUrl": "https://github.com/HotKeyIt/ahkdll-v1-release",
    },
    "ahk-h-v2-x64": {
        "oracle": "h-v2",
        "dialect": "h-v2",
        "version": "2.0-H",
        "isLatest": True,
        "upstreamUrl": "https://github.com/HotKeyIt/ahkdll-v2-release",
    },
    "ahk-h-v2-x86": {
        "oracle": "h-v2-x86",
        "dialect": "h-v2",
        "version": "2.0-H",
        "isLatest": True,
        "upstreamUrl": "https://github.com/HotKeyIt/ahkdll-v2-release",
    },
}


def read_pe(path):
    with open(path, "rb") as f:
        data = f.read()
    if len(data) < 0x40 or data[:2] != b"MZ":
        raise ValueError("not a DOS/PE executable (missing MZ)")
    sha256 = hashlib.sha256(data).hexdigest()
    e_lfanew = struct.unpack_from("<I", data, 0x3C)[0]
    if e_lfanew < 0x40 or e_lfanew + 24 > len(data):
        raise ValueError("invalid PE e_lfanew offset")
    sig = struct.unpack_from("<I", data, e_lfanew)[0]
    if sig != 0x4550:
        raise ValueError("not PE")
    mach, nsec, ts, _, _, opt_sz, _ = struct.unpack_from("<HHIIIHH", data, e_lfanew + 4)
    if mach not in (0x8664, 0x014C):
        raise ValueError(f"unsupported PE machine 0x{mach:04x} (expected x64/x86)")
    is64 = (mach == 0x8664)
    ib_off = e_lfanew + 24 + (24 if is64 else 28)
    ib_sz = 8 if is64 else 4
    if opt_sz < (24 + ib_sz) or ib_off + ib_sz > len(data):
        raise ValueError("truncated PE optional header")
    img_base = struct.unpack_from("<Q" if is64 else "<I", data, ib_off)[0]
    sec_off = e_lfanew + 24 + opt_sz
    if sec_off + nsec * 40 > len(data):
        raise ValueError("truncated PE section table")
    secs = []
    for i in range(nsec):
        name, vsz, va, rsz, rptr = struct.unpack_from("<8sIIII", data, sec_off + i * 40)
        secs.append((name.rstrip(b"\x00").decode("ascii", "replace"), va, vsz, rptr, rsz))

    def rva_to_off(rva):
        for _, va, vsz, rp, rs in secs:
            if va <= rva < va + max(vsz, rs):
                off = rp + (rva - va)
                return off if 0 <= off < len(data) else None
        return None

    def off_to_rva(off):
        for _, va, vsz, rp, rs in secs:
            if rp <= off < rp + rs:
                return va + (off - rp)
        return None

    return {
        "data": data,
        "sha256": sha256,
        "is64": is64,
        "bits": 64 if is64 else 32,
        "timestamp": ts,
        "imageBase": img_base,
        "secs": secs,
        "rva_to_off": rva_to_off,
        "off_to_rva": off_to_rva,
    }


def detect_quirks(dialect, version):
    """Returns declarative runtime quirk flags stored in Tier-1 profile JSON."""
    quirks = []
    if dialect == "v2.1" and version:
        v = version.strip()
        m = re.match(r"^2\.1-alpha\.(\d+)", v)
        if m:
            if int(m.group(1)) >= 41:
                quirks.append("moduleEntryStop")
        elif v.startswith("2.1-") or v.startswith("2.1."):
            quirks.append("moduleEntryStop")
        else:
            m2 = re.match(r"^(\d+)\.(\d+)", v)
            if m2 and (int(m2.group(1)) > 2 or (int(m2.group(1)) == 2 and int(m2.group(2)) > 1)):
                quirks.append("moduleEntryStop")
    return quirks


def analyze_binary(label, path, meta=None):
    pe = read_pe(path)
    data = pe["data"]
    is64 = pe["is64"]
    img_base = pe["imageBase"]
    rva_to_off = pe["rva_to_off"]
    off_to_rva = pe["off_to_rva"]
    text_sec = next((s for s in pe["secs"] if s[0] == ".text"), None)
    if text_sec is None:
        raise ValueError(f"missing .text section in {path}")
    t_va, _, t_rp, t_rs = text_sec[1], text_sec[2], text_sec[3], text_sec[4]
    t_end = min(len(data), t_rp + t_rs)

    def read_cstr(va):
        if va < img_base:
            return None
        off = rva_to_off(va - img_base)
        if off is None:
            return None
        end = data.find(b"\x00", off, off + 64)
        if end == -1:
            return None
        return data[off:end].decode("ascii", "replace")

    idx = data.find(b"breakpoint_set\x00")
    cmds = {}
    idx_rva = off_to_rva(idx) if idx != -1 else None
    if idx != -1 and idx_rva is not None:
        bp_va = img_base + idx_rva
        ptr_sz = 8 if is64 else 4
        stride = ptr_sz * 2
        pat = struct.pack("<Q" if is64 else "<I", bp_va)
        search_pos = 0
        while True:
            tbl_off = data.find(pat, search_pos)
            if tbl_off == -1:
                break
            search_pos = tbl_off + 1
            if tbl_off + stride > len(data):
                continue
            _, hit_fn_va = struct.unpack_from("<QQ" if is64 else "<II", data, tbl_off)
            if not (img_base + t_va <= hit_fn_va < img_base + t_va + t_rs):
                continue
            start = tbl_off
            while start >= stride:
                prev_va = struct.unpack_from("<Q" if is64 else "<I", data, start - stride)[0]
                s = read_cstr(prev_va)
                if not s or not s.replace("_", "").isalnum():
                    break
                start -= stride
            cur = start
            cand_cmds = {}
            for _ in range(40):
                if cur + stride > len(data):
                    break
                n_va, fn_va = struct.unpack_from("<QQ" if is64 else "<II", data, cur)
                s = read_cstr(n_va)
                if not s or not s.replace("_", "").isalnum():
                    break
                cand_cmds[s] = fn_va - img_base
                cur += stride
            if "run" in cand_cmds and len(cand_cmds) >= 5:
                cmds = cand_cmds
                break

    rvas = {}
    if "run" in cmds:
        rvas["dbgpCommands"] = cmds

    if "stop" in cmds:
        st_rva = cmds["stop"]
        st_off = rva_to_off(st_rva)
        if st_off is not None and is64:
            for j in range(0, 56):
                if st_off + j + 7 > len(data):
                    break
                op2 = data[st_off + j:st_off + j + 3]
                if op2 in (b"\x48\x8D\x0D", b"\x48\x8B\x0D"):
                    disp = struct.unpack_from("<i", data, st_off + j + 3)[0]
                    rvas["g_script"] = st_rva + j + 7 + disp
                    rvas["g_script_is_ptr"] = (op2[1] == 0x8B)
                    break
        elif st_off is not None:
            for j in range(0, 48):
                if st_off + j + 6 > len(data):
                    break
                if data[st_off + j] == 0xB9:  # mov ecx, imm32
                    addr = struct.unpack_from("<I", data, st_off + j + 1)[0]
                    if img_base + t_va + t_rs <= addr < img_base + 0x600000:
                        rvas["g_script"] = addr - img_base
                        rvas["g_script_is_ptr"] = False
                        break
                if data[st_off + j:st_off + j + 2] == b"\x8B\x0D":  # mov ecx, [imm32]
                    addr = struct.unpack_from("<I", data, st_off + j + 2)[0]
                    if img_base + t_va + t_rs <= addr < img_base + 0x600000:
                        rvas["g_script"] = addr - img_base
                        rvas["g_script_is_ptr"] = True
                        break

    m_socket = None
    pre_exec = None
    pre_abi = "rdx" if is64 else "stdcall_1"

    if is64:
        cmp_hits = {}
        for off in range(t_rp, max(t_rp, t_end - 8)):
            if data[off:off + 3] == b"\x48\x83\x3D" and data[off + 7] == 0xFF:
                rva = t_va + (off - t_rp)
                disp = struct.unpack_from("<i", data, off + 3)[0]
                tgt = rva + 8 + disp
                if tgt > t_va + t_rs:
                    cmp_hits.setdefault(tgt, []).append(rva)
        if cmp_hits:
            best_sock, locs = max(cmp_hits.items(), key=lambda kv: len(kv[1]))
            if len(locs) >= 5:
                m_socket = best_sock
                call_counts = {}
                for rva in locs:
                    off = rva_to_off(rva)
                    if off is None:
                        continue
                    for k in range(8, 44):
                        if off + k + 5 > len(data):
                            break
                        if data[off + k] == 0xE8:
                            rel = struct.unpack_from("<i", data, off + k + 1)[0]
                            tgt = rva + k + 5 + rel
                            if 0x1000 < tgt < t_va + t_rs:
                                call_counts[tgt] = call_counts.get(tgt, 0) + 1
                if call_counts:
                    pre_exec = max(call_counts.items(), key=lambda kv: kv[1])[0]
    else:
        cmp_hits = {}
        for off in range(t_rp, max(t_rp, t_end - 7)):
            if data[off:off + 2] == b"\x83\x3D" and data[off + 6] == 0xFF:
                addr = struct.unpack_from("<I", data, off + 2)[0]
                if img_base + t_va + t_rs <= addr < img_base + 0x600000:
                    cmp_hits.setdefault(addr - img_base, []).append(t_va + (off - t_rp))
        if cmp_hits:
            best_sock, locs = max(cmp_hits.items(), key=lambda kv: len(kv[1]))
            if len(locs) >= 5:
                m_socket = best_sock
                call_counts = {}
                for rva in locs:
                    off = rva_to_off(rva)
                    if off is None:
                        continue
                    for k in range(7, 36):
                        if off + k + 5 > len(data):
                            break
                        if data[off + k] == 0xE8:
                            rel = struct.unpack_from("<i", data, off + k + 1)[0]
                            tgt = rva + k + 5 + rel
                            if 0x1000 < tgt < t_va + t_rs:
                                call_counts[tgt] = call_counts.get(tgt, 0) + 1
                if call_counts:
                    pre_exec = max(call_counts.items(), key=lambda kv: kv[1])[0]

    # Detect PreExecLine ABI & mCurrLine from prologue
    if pre_exec is not None:
        rvas["preExecLine"] = pre_exec
        poff = rva_to_off(pre_exec)
        if poff is not None and is64:
            for k in range(0, 40):
                if poff + k + 7 > len(data):
                    break
                b3 = data[poff + k:poff + k + 3]
                if b3 == b"\x48\x89\x15":
                    pre_abi = "rdx"
                    disp = struct.unpack_from("<i", data, poff + k + 3)[0]
                    rvas["mCurrLine"] = pre_exec + k + 7 + disp
                    break
                if b3 == b"\x48\x89\x0D":
                    pre_abi = "rcx"
                    disp = struct.unpack_from("<i", data, poff + k + 3)[0]
                    rvas["mCurrLine"] = pre_exec + k + 7 + disp
                    break
        elif poff is not None:
            for k in range(0, 28):
                if poff + k + 6 > len(data):
                    break
                if data[poff + k:poff + k + 2] == b"\x89\x0D":
                    pre_abi = "stdcall_1" if b"\x8B\x4C\x24" in data[poff:poff + k] else "fastcall_rcx"
                    addr = struct.unpack_from("<I", data, poff + k + 2)[0]
                    rvas["mCurrLine"] = addr - img_base
                    break
        rvas["preExecLineAbi"] = pre_abi

    # Fallback for AHK_H v2 TLS-based PreExecLine: look for InterlockedExchangeAdd + mInternalState range check
    if pre_exec is None and is64 and "run" in cmds:
        run_rva = cmds["run"]
        lo_off = rva_to_off(max(t_va, run_rva - 0x4000))
        hi_off = rva_to_off(min(t_va + t_rs - 64, run_rva + 0x8000))
        if lo_off is not None and hi_off is not None and hi_off > lo_off:
            for off in range(lo_off, min(hi_off, len(data) - 8)):
                if (data[off:off + 5] == b"\xB8\x01\x00\x00\x00" and
                        data[off + 5:off + 8] == b"\xF0\x0F\xC1"):
                    fn_off = off
                    while fn_off > lo_off and data[fn_off - 1] not in (0xCC, 0xC3):
                        fn_off -= 1
                    pe_rva = off_to_rva(fn_off)
                    if pe_rva is not None:
                        pre_exec = pe_rva
                        rvas["preExecLine"] = pre_exec
                        rvas["preExecLineAbi"] = "rdx_this"
                        rvas["isTlsDebugger"] = True
                        break

    if m_socket is not None:
        rvas["mSocket"] = m_socket

    if is64 and "stack_get" in cmds:
        sg_rva = cmds["stack_get"]
        sg_off = rva_to_off(sg_rva)
        if sg_off is not None:
            for j in range(0, 512):
                if sg_off + j + 7 > len(data):
                    break
                if data[sg_off + j:sg_off + j + 3] == b"\x4C\x8B\x0D":
                    disp = struct.unpack_from("<i", data, sg_off + j + 3)[0]
                    rvas["sSourceFile"] = sg_rva + j + 7 + disp
                    break

    if is64 and "break" in cmds:
        brk_rva = cmds["break"]
        brk_off = rva_to_off(brk_rva)
        if brk_off is not None:
            for j in range(10, 32):
                if brk_off + j + 5 > len(data):
                    break
                if data[brk_off + j] in (0xE8, 0xE9):
                    rel = struct.unpack_from("<i", data, brk_off + j + 1)[0]
                    cand = brk_rva + j + 5 + rel
                    if data[brk_off + j] == 0xE8 or j > 11:
                        rvas["enterBreakState"] = cand
                        break

    merged_meta = dict(KNOWN_META.get(label, {}))
    if meta:
        merged_meta.update(meta)

    prof = {
        "name": label,
        "oracle": merged_meta.get("oracle", ""),
        "dialect": merged_meta.get("dialect", ""),
        "version": merged_meta.get("version", ""),
        "isLatest": bool(merged_meta.get("isLatest", False)),
        "upstreamUrl": merged_meta.get("upstreamUrl", ""),
        "license": GPL_RUNTIME_NOTE,
        "sha256": pe["sha256"],
        "bits": pe["bits"],
        "timestamp": pe["timestamp"],
        "imageBase": img_base,
        "rvas": rvas,
        "offsets": {
            "lineFileIndex": 2,
            "lineLineNumber": 4,
            "lineNextLine": 0x20 if is64 else 0x14,
            "lineBreakpoint": 0x38 if is64 else 0x20,
        },
    }
    quirks = merged_meta.get("quirks")
    if quirks is None:
        quirks = detect_quirks(prof["dialect"], prof["version"])
    if quirks:
        prof["quirks"] = list(quirks)
    return prof


def verify_paths(paths, profiles_dir=PROFILES_DIR):
    profiles = []
    if os.path.isdir(profiles_dir):
        for fn in sorted(os.listdir(profiles_dir)):
            if not fn.endswith(".json"):
                continue
            p = os.path.join(profiles_dir, fn)
            try:
                with open(p, "r", encoding="utf-8") as f:
                    profiles.append((fn, json.load(f)))
            except Exception:
                pass
    rc = 0
    for path in paths:
        if not os.path.isfile(path):
            print(f"MISSING {path}")
            rc = 1
            continue
        try:
            pe = read_pe(path)
        except Exception as exc:
            print(f"INVALID {path} ({exc})")
            rc = 1
            continue
        sha = pe["sha256"].lower()
        match = next(((fn, d) for fn, d in profiles if d.get("sha256", "").lower() == sha), None)
        if match:
            fn, d = match
            print(
                f"MATCH {path} -> {fn} (oracle={d.get('oracle')} version={d.get('version')} "
                f"isLatest={d.get('isLatest')} sha256={sha})"
            )
        else:
            print(f"NOMATCH {path} (bits={pe['bits']} ts={pe['timestamp']} sha256={sha})")
            rc = 1
    return rc


def normalize_sha256(raw):
    s = raw.strip().lower()
    if s.startswith("sha256:"):
        s = s[7:].strip()
    if len(s) != 64 or any(c not in "0123456789abcdef" for c in s):
        return None
    return s


def apply_set_hashes(specs, profiles_dir):
    if not os.path.isdir(profiles_dir):
        print(f"MISSING PROFILES DIR: {profiles_dir}")
        return 1
    entries = []
    for fn in sorted(os.listdir(profiles_dir)):
        if not fn.endswith(".json"):
            continue
        p = os.path.join(profiles_dir, fn)
        try:
            with open(p, "r", encoding="utf-8") as f:
                data = json.load(f)
            entries.append((fn, p, data))
        except Exception:
            pass

    for spec in specs:
        if "=" not in spec:
            print(f"Invalid --set-hash spec (expected TARGET=SHA256): {spec}")
            return 1
        target, raw_hash = spec.split("=", 1)
        target = target.strip()
        sha = normalize_sha256(raw_hash)
        if not sha:
            print(f"Invalid SHA-256 hash for {target}: {raw_hash}")
            return 1

        chosen = None
        for fn, p, data in entries:
            stem = fn[:-5] if fn.endswith(".json") else fn
            if target == fn or target == stem or data.get("name") == target:
                chosen = (fn, p, data)
                break
        if not chosen:
            tlow = target.lower()
            for fn, p, data in entries:
                if data.get("oracle", "").lower() == tlow and data.get("isLatest"):
                    chosen = (fn, p, data)
                    break
        if not chosen:
            print(f"Profile target not found in {profiles_dir}: {target}")
            return 1

        fn, p, data = chosen
        old_sha = data.get("sha256", "")
        data["sha256"] = sha
        with open(p, "w", encoding="utf-8") as f:
            json.dump(data, f, indent=2)
            f.write("\n")
        print(f"HASH  {fn} (oracle={data.get('oracle')}): {old_sha[:12]} -> {sha[:12]}")
    return 0


def demote_existing_latest(profiles_dir, oracle_name, keep_filename):
    if not oracle_name or not os.path.isdir(profiles_dir):
        return
    olow = oracle_name.lower()
    for fn in sorted(os.listdir(profiles_dir)):
        if not fn.endswith(".json") or fn == keep_filename:
            continue
        p = os.path.join(profiles_dir, fn)
        try:
            with open(p, "r", encoding="utf-8") as f:
                data = json.load(f)
            if data.get("oracle", "").lower() == olow and data.get("isLatest"):
                data["isLatest"] = False
                with open(p, "w", encoding="utf-8") as f:
                    json.dump(data, f, indent=2)
                    f.write("\n")
        except Exception:
            pass


def main():
    ap = argparse.ArgumentParser(description="Clean-room AutoHotkey PE checksum & RVA profiler")
    ap.add_argument(
        "--profiles-dir",
        default=PROFILES_DIR,
        metavar="PATH",
        help="Target profiles directory (default: profiles/)",
    )
    ap.add_argument(
        "--binary",
        action="append",
        default=[],
        metavar="LABEL=PATH",
        help="Profile a specific LABEL=PATH binary into profiles/<LABEL>.json",
    )
    ap.add_argument(
        "--verify",
        action="append",
        default=[],
        metavar="PATH",
        help="Verify whether PATH matches an existing SHA-256 profile in profiles/",
    )
    ap.add_argument(
        "--set-hash",
        action="append",
        default=[],
        metavar="TARGET=SHA256",
        help="Swap sha256 in an existing profile JSON matched by profile name or oracle (isLatest=true)",
    )
    ap.add_argument("--oracle", default="", help="Metadata 'oracle' name when using --binary (e.g. v2, v2.1)")
    ap.add_argument("--dialect", default="", help="Metadata 'dialect' when using --binary (e.g. v2, v2.1)")
    ap.add_argument("--version", default="", help="Metadata 'version' label when using --binary")
    ap.add_argument("--upstream-url", default="", help="Metadata 'upstreamUrl' when using --binary")
    ap.add_argument("--latest", action="store_true", help="Mark generated --binary profile as isLatest=true")
    args = ap.parse_args()

    profiles_dir = os.path.abspath(args.profiles_dir)

    if args.verify:
        raise SystemExit(verify_paths(args.verify, profiles_dir))

    if args.set_hash:
        raise SystemExit(apply_set_hashes(args.set_hash, profiles_dir))

    os.makedirs(profiles_dir, exist_ok=True)
    meta_override = {}
    if args.oracle:
        meta_override["oracle"] = args.oracle
    if args.dialect:
        meta_override["dialect"] = args.dialect
    if args.version:
        meta_override["version"] = args.version
    if args.upstream_url:
        meta_override["upstreamUrl"] = args.upstream_url
    if args.latest:
        meta_override["isLatest"] = True

    if args.binary:
        targets = []
        for spec in args.binary:
            if "=" not in spec:
                raise SystemExit(f"Invalid --binary spec (expected LABEL=PATH): {spec}")
            label, path = spec.split("=", 1)
            targets.append((label, path))
    else:
        def _pick(*cands):
            for c in cands:
                if os.path.isfile(c):
                    return c
            return cands[0]

        org = os.path.join(ROOT, "oracles")
        targets = [
            ("ahk-v2.0.35-x64", _pick(os.path.join(org, "v2", "AutoHotkey64.exe"), r"C:\Program Files\AutoHotkey\v2\AutoHotkey64.exe")),
            ("ahk-v2.0.35-x86", _pick(os.path.join(org, "v2", "AutoHotkey32.exe"), r"C:\Program Files\AutoHotkey\v2\AutoHotkey32.exe")),
            ("ahk-v2.1-alpha.41-x64", os.path.join(org, "v2.1", "AutoHotkey64.exe")),
            ("ahk-v2.1-alpha.41-x86", os.path.join(org, "v2.1", "AutoHotkey32.exe")),
            ("ahk-v2.1-alpha.39-x64", os.path.join(ROOT, "..", "refs", "ahk-v2.1-alpha.39", "extracted", "AutoHotkey64.exe")),
            ("ahk-v2.1-alpha.39-x86", os.path.join(ROOT, "..", "refs", "ahk-v2.1-alpha.39", "extracted", "AutoHotkey32.exe")),
            ("ahk-v1.1.37.02-x64", _pick(os.path.join(org, "v1", "AutoHotkeyU64.exe"), os.path.join(ROOT, "..", "refs", "ahk-v1.1.37.02", "AutoHotkeyU64.exe"))),
            ("ahk-v1.1.37.02-x86", _pick(os.path.join(org, "v1", "AutoHotkeyU32.exe"), os.path.join(ROOT, "..", "refs", "ahk-v1.1.37.02", "AutoHotkeyU32.exe"))),
            ("ahk-h-v1-x64", _pick(os.path.join(org, "h-v1", "x64w", "AutoHotkey.exe"), os.path.join(ROOT, "..", "ahkdll-v1-release", "x64w", "AutoHotkey.exe"))),
            ("ahk-h-v1-x86", _pick(os.path.join(org, "h-v1", "Win32w", "AutoHotkey.exe"), os.path.join(ROOT, "..", "ahkdll-v1-release", "Win32w", "AutoHotkey.exe"))),
            ("ahk-h-v2-x64", _pick(os.path.join(org, "h-v2", "x64w", "AutoHotkey.exe"), os.path.join(ROOT, "..", "ahkdll-v2-release", "x64w", "AutoHotkey.exe"))),
            ("ahk-h-v2-x86", _pick(os.path.join(org, "h-v2", "Win32w", "AutoHotkey.exe"), os.path.join(ROOT, "..", "ahkdll-v2-release", "Win32w", "AutoHotkey.exe"))),
        ]

    for label, path in targets:
        if not os.path.isfile(path):
            print(f"SKIP  {label} (missing {path})")
            continue
        prof = analyze_binary(label, path, meta=meta_override or None)
        out_name = f"{label}.json"
        if prof.get("isLatest") and prof.get("oracle"):
            demote_existing_latest(profiles_dir, prof["oracle"], out_name)
        out_path = os.path.join(profiles_dir, out_name)
        with open(out_path, "w", encoding="utf-8") as f:
            json.dump(prof, f, indent=2)
            f.write("\n")
        r = prof["rvas"]
        print(
            f"OK    {label}: oracle={prof['oracle']} ver={prof['version']} latest={prof['isLatest']} "
            f"sha={prof['sha256'][:12]} preExec={hex(r['preExecLine']) if 'preExecLine' in r else None} "
            f"abi={r.get('preExecLineAbi')} mSock={hex(r['mSocket']) if 'mSocket' in r else None} "
            f"g_script={hex(r['g_script']) if 'g_script' in r else None}"
        )


if __name__ == "__main__":
    main()
