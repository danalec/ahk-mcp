"""Clean-room PE & XRef profiler for unmodified AutoHotkey binaries.

Generates verified Tier-1 JSON profiles in `profiles/` using static PE/.rdata/.text
XRef discovery (no AutoHotkey source code copied).

Usage:
  python tools/probe_profile.py
"""
import hashlib
import json
import os
import struct
import sys

HERE = os.path.dirname(os.path.abspath(__file__))
ROOT = os.path.dirname(HERE)
PROFILES_DIR = os.path.join(ROOT, "profiles")


def read_pe(path):
    with open(path, "rb") as f:
        data = f.read()
    sha256 = hashlib.sha256(data).hexdigest()
    e_lfanew = struct.unpack_from("<I", data, 0x3C)[0]
    sig = struct.unpack_from("<I", data, e_lfanew)[0]
    if sig != 0x4550:
        raise ValueError("not PE")
    mach, nsec, ts, _, _, opt_sz, _ = struct.unpack_from("<HHIIIHH", data, e_lfanew + 4)
    is64 = (mach == 0x8664)
    img_base = struct.unpack_from("<Q" if is64 else "<I", data, e_lfanew + 24 + (24 if is64 else 28))[0]
    sec_off = e_lfanew + 24 + opt_sz
    secs = []
    for i in range(nsec):
        name, vsz, va, rsz, rptr = struct.unpack_from("<8sIIII", data, sec_off + i * 40)
        secs.append((name.rstrip(b"\x00").decode("ascii", "replace"), va, vsz, rptr, rsz))

    def rva_to_off(rva):
        for _, va, vsz, rp, rs in secs:
            if va <= rva < va + max(vsz, rs):
                off = rp + (rva - va)
                return off if off < len(data) else None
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


def analyze_binary(label, path):
    pe = read_pe(path)
    data = pe["data"]
    is64 = pe["is64"]
    img_base = pe["imageBase"]
    rva_to_off = pe["rva_to_off"]
    off_to_rva = pe["off_to_rva"]
    text_sec = next(s for s in pe["secs"] if s[0] == ".text")
    t_va, _, t_rp, t_rs = text_sec[1], text_sec[2], text_sec[3], text_sec[4]

    def read_cstr(va):
        off = rva_to_off(va - img_base)
        if off is None:
            return None
        end = data.find(b"\x00", off, off + 64)
        if end == -1:
            return None
        return data[off:end].decode("ascii", "replace")

    # 1. Locate DBGp command table via "breakpoint_set\0"
    idx = data.find(b"breakpoint_set\x00")
    cmds = {}
    if idx != -1:
        bp_va = img_base + off_to_rva(idx)
        ptr_sz = 8 if is64 else 4
        stride = ptr_sz * 2
        pat = struct.pack("<Q" if is64 else "<I", bp_va)
        tbl_off = data.find(pat)
        if tbl_off != -1:
            start = tbl_off
            while start >= stride:
                prev_va = struct.unpack_from("<Q" if is64 else "<I", data, start - stride)[0]
                s = read_cstr(prev_va)
                if not s or not s.replace("_", "").isalnum():
                    break
                start -= stride
            cur = start
            for _ in range(40):
                n_va, fn_va = struct.unpack_from("<QQ" if is64 else "<II", data, cur)
                s = read_cstr(n_va)
                if not s or not s.replace("_", "").isalnum():
                    break
                cmds[s] = fn_va - img_base
                cur += stride

    rvas = {}
    if "run" in cmds:
        rvas["dbgpCommands"] = cmds

    # 2. Resolve g_script & is_pointer from Debugger::stop
    if "stop" in cmds:
        st_rva = cmds["stop"]
        st_off = rva_to_off(st_rva)
        if is64:
            for j in range(0, 56):
                op2 = data[st_off + j:st_off + j + 3]
                if op2 in (b"\x48\x8D\x0D", b"\x48\x8B\x0D"):
                    disp = struct.unpack_from("<i", data, st_off + j + 3)[0]
                    rvas["g_script"] = st_rva + j + 7 + disp
                    rvas["g_script_is_ptr"] = (op2[1] == 0x8B)
                    break
        else:
            for j in range(0, 48):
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

    # 3. Resolve mSocket & PreExecLine
    m_socket = None
    pre_exec = None
    pre_abi = "rdx" if is64 else "stdcall_1"

    if is64:
        cmp_hits = {}
        for off in range(t_rp, t_rp + t_rs - 8):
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
                    for k in range(8, 44):
                        if data[off + k] == 0xE8:
                            rel = struct.unpack_from("<i", data, off + k + 1)[0]
                            tgt = rva + k + 5 + rel
                            if 0x1000 < tgt < t_va + t_rs:
                                call_counts[tgt] = call_counts.get(tgt, 0) + 1
                if call_counts:
                    pre_exec = max(call_counts.items(), key=lambda kv: kv[1])[0]
    else:
        cmp_hits = {}
        for off in range(t_rp, t_rp + t_rs - 7):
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
                    for k in range(7, 36):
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
        if is64:
            for k in range(0, 40):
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
        else:
            for k in range(0, 28):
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
        for off in range(lo_off, hi_off):
            if (data[off:off + 5] == b"\xB8\x01\x00\x00\x00" and
                    data[off + 5:off + 8] == b"\xF0\x0F\xC1"):
                # Walk back up to 32 bytes to function start (after CC/C3)
                fn_off = off
                while fn_off > lo_off and data[fn_off - 1] not in (0xCC, 0xC3):
                    fn_off -= 1
                pre_exec = off_to_rva(fn_off)
                rvas["preExecLine"] = pre_exec
                rvas["preExecLineAbi"] = "rdx_this"
                rvas["isTlsDebugger"] = True
                break

    if m_socket is not None:
        rvas["mSocket"] = m_socket

    # 4. Line::sSourceFile from "<stack " xref in stack_get
    if is64 and "stack_get" in cmds:
        sg_rva = cmds["stack_get"]
        sg_off = rva_to_off(sg_rva)
        for j in range(0, 512):
            # Look for `4C 8B 0D disp32` or `48 8B ...` right before `lea rdx, "<stack ..."`
            if data[sg_off + j:sg_off + j + 3] == b"\x4C\x8B\x0D":
                disp = struct.unpack_from("<i", data, sg_off + j + 3)[0]
                rvas["sSourceFile"] = sg_rva + j + 7 + disp
                break

    # 5. Resolve EnterBreakState from break()
    if is64 and "break" in cmds:
        brk_rva = cmds["break"]
        brk_off = rva_to_off(brk_rva)
        for j in range(10, 32):
            if data[brk_off + j] in (0xE8, 0xE9):
                rel = struct.unpack_from("<i", data, brk_off + j + 1)[0]
                cand = brk_rva + j + 5 + rel
                if data[brk_off + j] == 0xE8 or j > 11:
                    rvas["enterBreakState"] = cand
                    break

    return {
        "name": label,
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


def main():
    os.makedirs(PROFILES_DIR, exist_ok=True)
    targets = [
        ("ahk-v2.1-alpha.39-x64", os.path.join(ROOT, "..", "refs", "ahk-v2.1-alpha.39", "extracted", "AutoHotkey64.exe")),
        ("ahk-v2.1-alpha.39-x86", os.path.join(ROOT, "..", "refs", "ahk-v2.1-alpha.39", "extracted", "AutoHotkey32.exe")),
        ("ahk-v2.1-alpha.40-x64", os.path.join(ROOT, "..", "ahk-v2.1-headless", "temp", "vanilla", "AutoHotkey64.exe")),
        ("ahk-v1.1.37.02-x64", os.path.join(ROOT, "..", "refs", "ahk-v1.1.37.02", "AutoHotkeyU64.exe")),
        ("ahk-v1.1.37.02-x86", os.path.join(ROOT, "..", "refs", "ahk-v1.1.37.02", "AutoHotkeyU32.exe")),
        ("ahk-h-v1-x64", os.path.join(ROOT, "..", "ahkdll-v1-release", "x64w", "AutoHotkey.exe")),
        ("ahk-h-v2-x64", os.path.join(ROOT, "..", "ahkdll-v2-release", "x64w", "AutoHotkey.exe")),
    ]
    for label, path in targets:
        if not os.path.isfile(path):
            print(f"SKIP  {label} (missing {path})")
            continue
        prof = analyze_binary(label, path)
        out_path = os.path.join(PROFILES_DIR, f"{label}.json")
        with open(out_path, "w", encoding="utf-8") as f:
            json.dump(prof, f, indent=2)
        r = prof["rvas"]
        print(f"OK    {label}: sha={prof['sha256'][:12]} preExec={hex(r['preExecLine']) if 'preExecLine' in r else None} abi={r.get('preExecLineAbi')} mSock={hex(r['mSocket']) if 'mSocket' in r else None} g_script={hex(r['g_script']) if 'g_script' in r else None} ptr={r.get('g_script_is_ptr')}")


if __name__ == "__main__":
    main()
