# src/launcher

## Overview
Architecture-matched Windows launcher and live-process attacher compiled separately for x64 (`bin/ahk-mcp-launch-x64.exe`) and x86 (`bin/ahk-mcp-launch-x86.exe`). Reads a JSON launch/attach specification file, spawns a suspended AutoHotkey target or opens a running PID, loads the bitness-matched agent DLL (`ahk-mcp-agent-x64.dll` or `ahk-mcp-agent-x86.dll`), invokes exported `Start(ipc::AgentConfig*)`, and prints a single-line JSON status result to stdout.

## Interface
- `wmain(int argc, wchar_t **argv)` — parses `--spec <path>`, selects launch or attach mode, loads agent DLL, and exits `0` on success (`2` spec/JSON/missing-pid error, `3` `OpenProcess`/`InspectFile`/bitness mismatch, `4` attach or launch spawn failure, `5` agent init failure) `[launcher.cpp:wmain]`, `[launcher.cpp:--spec]`.
- Spec JSON schema read by `wmain`:
  - Shared fields mapped into `ipc::AgentConfig`: `mode` (`"attach"` sets `attach_mode = 1`, else `0`), `suppressAllDialogs`, `validateOnly`, `traceEnabled`, `traceCapacity`, `win32CategoriesMask`, `debugPort`, `installHooks`, `fastTraceBypass`, `pipeName`, `profilesDir`, `scriptPath` `[launcher.cpp:wmain]`.
  - Attach mode (`mode == "attach"`): `pid` (DWORD) `[launcher.cpp:wmain]`.
  - Launch mode (`mode != "attach"`): `target`, `cmdLine`, `cwd`, `desktop`, `stdInHandle`, `stdOutHandle`, `stdErrHandle`, `env` (JSON string map), `leaveSuspended` `[launcher.cpp:wmain]`.
  - AutoItX host mode (`mode == "autoitx"`): `target` is the AutoItX DLL path; the launcher loads the DLL, sets `autoitx_host = 1`, starts the agent in-process (`LoadAndStart(GetCurrentProcess(), ...)`), writes `{"ok":true,"pid":...}`, closes stdout/stderr and stays alive pumping messages while the agent serves the hosted `AU3_*` calls over the pipe `[launcher.cpp:wmain]`.
- `LoadAndStart(HANDLE process, DWORD pid, const std::wstring &payload_path, const ipc::AgentConfig &cfg, std::string &err_msg)` — loads agent DLL via remote `LoadLibraryW`, resolves target module base, writes remote `AgentConfig`, and calls remote `Start` `[launcher.cpp:LoadAndStart]`.
- Stdout JSON protocol helpers: `WriteResult` (`{"ok":true,"pid":<pid>}`) and `WriteError` (`{"ok":false,"error":"<msg>"[,"win32Error":<code>]}`) `[launcher.cpp:WriteResult]`, `[launcher.cpp:WriteError]`.
- Internal helpers: `SelfExe`, `DirOf`, `ReadFileBytes`, `RemoteModule`, `CopyWStr` `[launcher.cpp:SelfExe]`, `[launcher.cpp:RemoteModule]`.

## Invariants
- Rejects spec files missing, unreadable, exceeding `16 * 1024 * 1024` bytes, or whose parsed JSON root is not an object (`spec.IsObject()`) `[launcher.cpp:ReadFileBytes]`, `[launcher.cpp:wmain]`.
- Enforces strict architecture parity: selects `ahk-mcp-agent-x64.dll` (`kSelfBits == 64`) or `ahk-mcp-agent-x86.dll` (`kSelfBits == 32`) next to `SelfExe()`, rejects attach targets where `pe::ProcessBitness(proc)` returns non-zero `!= kSelfBits`, and rejects launch targets where `pe::InspectFile` fails or `info.bits != kSelfBits` `[launcher.cpp:wmain]`.
- Stamps `ipc::AgentConfig` with `magic = ipc::kAgentMagic` and `version = ipc::kAgentVersion`, and copies wide strings via `CopyWStr` with guaranteed NUL-termination `[launcher.cpp:wmain]`, `[launcher.cpp:CopyWStr]`.
- `LoadAndStart` requires the agent DLL to export `Start`, requires `RemoteModule` to locate the loaded DLL in the target process, waits up to `20000` ms per remote thread, requires `Start()` remote thread exit code `== 1`, and frees `remote_cfg` only after `Start()` returns `[launcher.cpp:LoadAndStart]`.

## Side Effects
- Reads the spec JSON file from disk via `CreateFileW`/`ReadFile` and writes JSON status lines to `STD_OUTPUT_HANDLE` `[launcher.cpp:ReadFileBytes]`, `[launcher.cpp:WriteResult]`.
- In launch mode, applies `spec["env"]` pairs to the launcher process environment via `SetEnvironmentVariableW` before spawning the suspended target via `isolation::SpawnProcessWithHandles`, then either resumes the primary thread (`ResumeThread` unless `leaveSuspended` is true) or terminates the child (`TerminateProcess(..., 1)`) if `LoadAndStart` fails `[launcher.cpp:wmain]`.
- In attach mode, opens the target process with `OpenProcess(PROCESS_CREATE_THREAD | PROCESS_QUERY_INFORMATION | PROCESS_VM_OPERATION | PROCESS_VM_WRITE | PROCESS_VM_READ | SYNCHRONIZE, ...)` `[launcher.cpp:wmain]`.
- Temporarily loads/frees the agent DLL inside the launcher process (`LoadLibraryW`/`FreeLibrary`) to compute `Start` export RVA, allocates/writes/frees target virtual memory (`VirtualAllocEx`/`WriteProcessMemory`/`VirtualFreeEx`), takes module snapshots (`CreateToolhelp32Snapshot(TH32CS_SNAPMODULE, pid)`), and spawns two remote threads (`LoadLibraryW` and `Start`) in the target process `[launcher.cpp:LoadAndStart]`, `[launcher.cpp:RemoteModule]`.

## Verification
- Run: `python -I test\run.py`
