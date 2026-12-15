# Setup Guide by Operating System

← [Back to README](../README.md) · Related: [Configuration & MCP Tools](./configuration.md) · [Oracles & Checksums](./oracles-and-checksums.md) · [VST-Patchbay Monitor](./monitor.md)

Because AutoHotkey (`v1.1`, `v2.0`, `v2.1-alpha`, `AutoHotkey_H`) and `ahk-mcp`'s in-process injector/payload (`ahk-mcp.exe`, `ahk-mcp-launch-*.exe`, `ahk-mcp-agent-*.dll`) are native Win32/x64 subsystems, full execution and debugging require a **Windows host** (native Windows or WSL2 interop). On **Linux, FreeBSD, and macOS**, you can natively build and run the VST-Patchbay Monitor (`ahk-mcp-monitor`) and Python tooling (`fetch_oracles.py`, `probe_profile.py`), or connect IDE clients over TCP / Streamable HTTP to a Windows host or sibling Rust `ahk --serve` instance.

## Platform Support Matrix

| OS / Environment | Native Core (`ahk-mcp.exe` + Injector/DLL) | AutoHotkey Execution & DBGp | VST Monitor (`ahk-mcp-monitor`) | Oracle & Profile Scripts (`tools/*.py`) | Test Suite (`test/run.py`) |
|---|---|---|---|---|---|
| **Windows 10 / 11 (x64)** | Full native | Full native (`v1`, `v2`, `v2.1`, `h-v1`, `h-v2`, Rust `ahk`) | Full Win32 GUI + tray + CLI | Full native | Full (all 21 gates) |
| **WSL2 (Linux on Windows)** | Via WSL–Windows interop (`ahk-mcp.exe`) | Full via interop (repo on `/mnt/c/...`) | Win32 `.exe` OR native Linux X11 binary under WSLg | `python.exe` (full) or `python3` (downloads/inspection) | Full via `python.exe -I test\run.py` |
| **Linux & FreeBSD** | Connect remotely (Windows host / Rust `ahk --serve`) | Remote only (Win32 API required locally) | Native X11 floating GUI (`dlopen("libX11.so.6")`) + CLI (`--check`, `--json`, `--dump-bmp`) | `python3 tools/fetch_oracles.py` / `probe_profile.py` | Remote / monitor CLI checks only |
| **macOS** | Connect remotely (Windows VM/host / Rust `ahk --serve`) | Remote only (Win32 API required locally) | Native headless CLI (`--check`, `--json`, `--smoke`, `--dump-bmp`); GUI targets Win32/X11 | `python3 tools/fetch_oracles.py` / `probe_profile.py` | Remote / monitor CLI checks only |

---

## 1. Windows 10 / 11 (Full Native Setup)

### Quick Install (Prebuilt Release)

For most users, no compiler is required — download the installer from [GitHub Releases](https://github.com/danalec/ahk-mcp/releases/latest) (`ahk-mcp-<ver>-x86_64-setup.exe` or `.msi`), or install the portable suite with one PowerShell command:

```powershell
irm https://raw.githubusercontent.com/danalec/ahk-mcp/main/install.ps1 | iex
```

Then fetch AutoHotkey runtimes and open the browser Live Inspector:

```powershell
fetch-oracles.ps1 download all --pin-profiles --verify --smoke
ahk-mcp-ui.cmd
```

### Build from Source — Prerequisites

- **Visual Studio 2022 / Build Tools** with the **Desktop development with C++** workload, including **both x64 and x86 MSVC build tools** (`vcvars64.bat` and `vcvars32.bat`).
- **Python 3.10+** (`python` on `PATH`) for oracle fetching, profile verification, and running `test\run.py`.
- **Rust toolchain (edition 2024 / stable)** *(optional)* — only needed if building `bin\ahk-mcp-monitor.exe`.

### Build, Fetch Oracles & Verify

Run from a PowerShell prompt in the repository root:

```powershell
# 1. Build ahk-mcp.exe, x64/x86 launchers, and x64/x86 agent DLLs:
.\build.ps1

# 2. Download verified upstream AutoHotkey releases into .\oracles\ + verify injection:
.\fetch-oracles.ps1 download all --pin-profiles --verify --smoke

# Or map existing local installations instead of downloading:
.\fetch-oracles.ps1 use v2="C:\Program Files\AutoHotkey\v2" h-v2="D:\Tools\AutoHotkey_H"

# 3. Optional: create custom config (e.g. compact mode / upstreams / Security 3-Lite):
Copy-Item .\oracles.example.json .\oracles.json

# 4. Optional: build the floating VST-Patchbay Monitor:
.\monitor\build.ps1

# 5. Run all 21 regression gates:
python -I test\run.py
```

### Windows Installer (`.msi` & Dark-Theme `-setup.exe`)

After building `bin\` (including `bin\ahk-mcp-monitor.exe`), you can package a per-machine WiX 7 `.msi` and a compact dark-theme Burn `-setup.exe` bootstrapper with custom artwork under `.dist\`:

```powershell
powershell.exe -NoProfile -ExecutionPolicy Bypass -File packaging\build-installer.ps1 -Version 2.0.2 -Force
```

See [`packaging/README.md`](../packaging/README.md) for asset regeneration, standalone MSI/Bundle switches, and silent install flags.

### MCP Client Configuration (Antigravity / Claude Desktop / Cursor)

- **Antigravity**: `%USERPROFILE%\.gemini\antigravity\mcp_config.json` (or `.gemini\config\mcp_config.json`)
- **Claude Desktop**: `%APPDATA%\Claude\claude_desktop_config.json`

Use **Windows backslashes** (`\\` in JSON):

```json
{
  "mcpServers": {
    "ahk-mcp": {
      "command": "C:\\path\\to\\ahk-mcp\\bin\\ahk-mcp.exe",
      "args": [
        "--tool-profile", "compact",
        "--config", "C:\\path\\to\\ahk-mcp\\oracles.json",
        "--profiles-dir", "C:\\path\\to\\ahk-mcp\\profiles"
      ]
    }
  }
}
```

> [!TIP]
> Add `"--lock-config"` to `args` (or `"security": { "lockConfig": true }` in `oracles.json`) in production/agent setups so runtime calls cannot alter `oracle_config` paths or add/remove aggregated upstream servers.
>
> **Optional Ghidra Bridge**: For crash-sync, xrefs, and decompilation (`ghydra_*` tools), the recommended GhydraMCP server is **[TeskesLab/GhydraMCP](https://github.com/TeskesLab/GhydraMCP/)** (auto-discovered by `ahk-mcp.exe` on `127.0.0.1:8192..8207`).

---

## 2. WSL2 (Windows Host + Linux Shell)

When developing from a WSL2 Linux shell while executing Win32 AutoHotkey binaries on the Windows host:

1. **Keep the repository on the Windows filesystem** (e.g. `C:\Users\<you>\src\ahk-mcp`, accessed in WSL as `/mnt/c/Users/<you>/src/ahk-mcp`) so Win32 `ahk-mcp.exe` and AutoHotkey interpreters can read files natively without `\\wsl$` UNC issues.
2. **Use Windows interop tools** with `< /dev/null` and single-quoted Windows paths (`'C:\...'`) so background/GUI handles don't hang waiting on WSL stdin:

```bash
# Build all 5 Win32/x64 C++ binaries:
powershell.exe -NoProfile -ExecutionPolicy Bypass -File 'C:\path\to\ahk-mcp\build.ps1' < /dev/null

# Fetch & organize AutoHotkey binaries:
python.exe -I 'C:\path\to\ahk-mcp\tools\fetch_oracles.py' download all --pin-profiles --verify < /dev/null

# Run the full 17-suite test harness via Windows Python:
python.exe -I -u 'C:\path\to\ahk-mcp\test\run.py' < /dev/null
```

### Critical WSL2 Path Rule

- **Windows-hosted IDE** (Antigravity / Cursor / Claude Desktop on Windows): Always configure `"command"` and `"args"` with **Windows paths** (`C:\\path\\to\\...`), never `/mnt/c/...`.
- **WSL2-hosted CLI agent**: You may invoke `/mnt/c/path/to/ahk-mcp/bin/ahk-mcp.exe` via WSL interop as the stdio `"command"`, **but every path argument passed to `ahk-mcp.exe`** (`--config`, `--profiles-dir`, `--rust-ahk`, and all paths inside `oracles.json`) **must still use Windows format (`C:\...`)** because `ahk-mcp.exe` itself is a Win32 process.
- **VST Monitor under WSL2**: Run `.\bin\ahk-mcp-monitor.exe` on the Windows side, or compile the native Linux binary under WSL2 + WSLg (`DISPLAY` set) — see Section 3 below.

---

## 3. Linux & FreeBSD

`ahk-mcp.exe`, `ahk-mcp-launch-*.exe`, and `ahk-mcp-agent-*.dll` target Windows APIs (`VirtualAllocEx`, `SetWindowsHookEx`, Win32 Desktops) and do not run natively on Linux/FreeBSD. However, the **VST-Patchbay Monitor (`ahk-mcp-monitor`)** has a native `#![no_std]` + X11 backend (`monitor/crates/x11`) that loads `libX11.so.6` at runtime via `dlopen` with **zero `-lX11` link-time dependency**, and all Python oracle tools work natively.

### Prerequisites

- **Rust toolchain** (edition 2024 / stable `cargo`)
- **For the floating GUI** *(optional)*: An X11 or XWayland session with `libX11.so.6` installed (standard on X11 desktops and WSLg) and `DISPLAY` set in the environment. Headless CLI mode works with **no X11 libraries installed**.
- **Python 3.10+** *(optional)* for `tools/fetch_oracles.py` and `tools/probe_profile.py`.

### Quick Install & Run `ahk-mcp-monitor`

```bash
# Install prebuilt x86_64 / ARM64 monitor binary (Linux):
curl -fsSL https://raw.githubusercontent.com/danalec/ahk-mcp/main/install.sh | sh

# Or build native release binary from source (Linux & FreeBSD):
cargo build --release --manifest-path monitor/Cargo.toml

# Launch floating VST patchbay GUI (uses ~/.gemini/antigravity/mcp_config.json):
./monitor/target/release/ahk-mcp-monitor
./monitor/target/release/ahk-mcp-monitor --mini --theme nord

# Point explicitly to MCP & oracle configs:
./monitor/target/release/ahk-mcp-monitor \
  --config ~/.gemini/antigravity/mcp_config.json \
  --oracles ./oracles.json

# Headless CLI diagnostics (no DISPLAY / X11 required):
./monitor/target/release/ahk-mcp-monitor --all --json --smoke
./monitor/target/release/ahk-mcp-monitor --dump-bmp patchbay.bmp --dump-mini-bmp mini.bmp
```

### Connecting to AutoHotkey Remotely (Windows Host / Rust `ahk --serve`)

- To probe or aggregate a remote Rust `ahk --serve` TCP server (or a Windows bridge exposing `ahk-mcp`), add a `"tcp"` or `"url"` entry in `oracles.json` / `mcp_config.json` (see [Configuration & MCP Tools](./configuration.md#aggregating-other-mcp-servers-upstreams)):

```json
{
  "upstreams": {
    "ahkrs": {
      "tcp": "<windows-host>:7739",
      "token": "<AHK_MCP_TOKEN>"
    }
  }
}
```

---

## 4. macOS

Quick install of prebuilt universal `ahk-mcp-monitor`:

```sh
curl -fsSL https://raw.githubusercontent.com/danalec/ahk-mcp/main/install.sh | sh
```

Or build natively with `cargo` for **headless diagnostics, JSON reporting, and BMP chassis snapshots**:

```bash
cargo build --release --manifest-path monitor/Cargo.toml

# Headless semaphore / latency / smoke probe across configured MCP servers:
./monitor/target/release/ahk-mcp-monitor --all --json --smoke
./monitor/target/release/ahk-mcp-monitor --check --smoke

# Auto-discover or specify MCP configs:
./monitor/target/release/ahk-mcp-monitor \
  --config "$HOME/.gemini/antigravity/mcp_config.json" --json

# Render full & mini patchbay racks offline to 24-bit BMP:
./monitor/target/release/ahk-mcp-monitor --dump-bmp patchbay.bmp --dump-mini-bmp mini.bmp
```

> [!NOTE]
> The interactive floating window in `monitor/` currently implements backends for **Win32** (`monitor/crates/win`) and **Linux/FreeBSD X11** (`monitor/crates/x11`). On macOS, passing UI launch flags without `--check`, `--json`, or `--dump-bmp` will report that no floating GUI backend is compiled for macOS — use the headless CLI flags above.

Client config paths on macOS for connecting to a remote Windows `ahk-mcp` host or Rust `ahk --serve`:

- **Antigravity**: `~/.gemini/antigravity/mcp_config.json`
- **Claude Desktop**: `~/Library/Application Support/Claude/claude_desktop_config.json`

---

## 5. Common OS-Specific Troubleshooting

- **`bin\ahk-mcp.exe` is locked during `.\build.ps1`**: If your IDE currently holds `ahk-mcp.exe` open over stdio, `build.ps1` automatically renames the running `.exe` to `ahk-mcp.exe.old-<id>` and links the fresh binary cleanly. Reload/restart the MCP client to pick up the new binary.
- **`build.ps1` fails looking for `vcvars32.bat`**: Both **x64 and x86** MSVC toolsets are required because `ahk-mcp` builds architecture-matched `x64` and `x86` injectors and agent DLLs. Install the x86 MSVC build tools component in Visual Studio Installer, or pass `-Vcvars64` / `-Vcvars32` explicitly.
- **`ahk-mcp.exe` cannot find `oracles.json` or AutoHotkey `.exe` paths under WSL2**: Verify paths inside `mcp_config.json` and `oracles.json` use Windows format (`C:\...`), not `/mnt/c/...`.
- **`ahk-mcp-monitor` exits on Linux reporting X11 unavailable**: Ensure `DISPLAY` is exported (`echo $DISPLAY`) and `libX11.so.6` is installed, or run with `--check` / `--json` / `--dump-bmp` for headless mode.
- **GitHub rate limit during `fetch-oracles.ps1`**: Set `$env:GITHUB_TOKEN = "<pat>"` (or `GH_TOKEN` in shell) before running `download` commands; `fetch_oracles.py` automatically sends `Authorization: Bearer ...` and retries transient socket resets.
