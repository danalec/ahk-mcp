# tools

## Overview
Offline PE profile generator utility that inspects local vanilla AutoHotkey binaries (`v1.1`, `v2.1-alpha`, `AutoHotkey_H v1/v2`, x64 and x86) and emits Tier-1 JSON RVA and struct-offset profiles under `../profiles/`.

## Interface
- `HERE`, `ROOT`, `PROFILES_DIR`, `GPL_RUNTIME_NOTE`, `KNOWN_META` — module path constants and metadata registry mapping supported `(dialect, bits)` latest releases without redistributing binaries `[probe_profile.py:HERE]`, `[probe_profile.py:PROFILES_DIR]`, `[probe_profile.py:KNOWN_META]`.
- `read_pe(path) -> dict` — parses PE32/PE32+ COFF/Optional headers and sections; returns `{data, sha256, is64, bits, timestamp, imageBase, secs, rva_to_off, off_to_rva}` (nested helpers `rva_to_off` and `off_to_rva`) `[probe_profile.py:read_pe]`, `[probe_profile.py:rva_to_off]`, `[probe_profile.py:off_to_rva]`.
- `analyze_binary(label, path, meta=None) -> dict` — statically discovers `dbgpCommands`, `g_script`, `g_script_is_ptr`, `preExecLine`, `mCurrLine`, `preExecLineAbi`, `isTlsDebugger`, `mSocket`, `sSourceFile`, `enterBreakState`, and `Line` struct offsets via nested `read_cstr(va)`, annotated with `oracle`, `dialect`, `version`, `isLatest`, `upstreamUrl`, and `license` `[probe_profile.py:analyze_binary]`, `[probe_profile.py:read_cstr]`.
- `verify_paths(paths, profiles_dir=PROFILES_DIR) -> int` — computes SHA-256 checksums for local binaries and checks whether they match verified profiles under `profiles_dir` (`isLatest` status included) `[probe_profile.py:verify_paths]`.
- `normalize_sha256(raw) -> str | None`, `apply_set_hashes(specs, profiles_dir) -> int`, `demote_existing_latest(profiles_dir, oracle_name, keep_filename) -> None` — validate 64-hex SHA-256 digests, swap `"sha256"` in existing profile JSON files matched by profile stem or `isLatest` oracle name, and demote prior `isLatest` flags when `--latest` replaces an oracle release `[probe_profile.py:normalize_sha256]`, `[probe_profile.py:apply_set_hashes]`, `[probe_profile.py:demote_existing_latest]`.
- `main() -> None` — CLI entry point supporting `--profiles-dir PATH`, `--binary LABEL=PATH`, `--verify PATH`, `--set-hash TARGET=SHA256`, and metadata overrides (`--oracle`, `--dialect`, `--version`, `--upstream-url`, `--latest`), or probing default local AutoHotkey paths when invoked with no arguments `[probe_profile.py:main]`.

## Invariants
- `read_pe` validates `e_lfanew` PE signature `== 0x4550` (`ValueError("not PE")` otherwise) and derives 64-bit vs. 32-bit strictly from COFF machine `== 0x8664` `[probe_profile.py:read_pe]`.
- `rva_to_off` maps only RVAs inside `va <= rva < va + max(vsz, rs)` with `off < len(data)`; `off_to_rva` maps only offsets inside `rp <= off < rp + rs` `[probe_profile.py:rva_to_off]`, `[probe_profile.py:off_to_rva]`.
- `analyze_binary` requires a `.text` section, bounds `read_cstr` reads to 64 bytes, validates `dbgpCommands` only when `"run"` is found within 40 forward entries of `s.replace("_", "").isalnum()` strings, requires `>= 5` `cmp ..., -1` sites for `mSocket`/`preExecLine` discovery, constrains 32-bit data addresses to `[img_base + t_va + t_rs, img_base + 0x600000)`, and restricts x64 `enterBreakState` scans to `0xE8`/`0xE9` targets at offsets `10..31` of the `"break"` handler with `j > 11` `[probe_profile.py:analyze_binary]`, `[probe_profile.py:read_cstr]`.
- `normalize_sha256` rejects non-64-hex values; `apply_set_hashes` exits non-zero if `TARGET` matches neither a filename/stem nor an `isLatest: true` oracle profile `[probe_profile.py:normalize_sha256]`, `[probe_profile.py:apply_set_hashes]`.
- `main` skips any configured binary whose path does not satisfy `os.path.isfile(path)` `[probe_profile.py:main]`.

## Side Effects
- Reads target AutoHotkey `.exe`/`.dll` binaries from disk `[probe_profile.py:read_pe]`.
- Ensures target `profiles_dir` exists (`os.makedirs(profiles_dir, exist_ok=True)`), writes or updates UTF-8 JSON profile files in `profiles_dir`, and prints `SKIP` / `OK` / `HASH` lines to stdout `[probe_profile.py:main]`, `[probe_profile.py:apply_set_hashes]`.

## Verification
- Run: `python -I test\run.py`
- Regenerate Tier-1 profiles: `python tools\probe_profile.py`
