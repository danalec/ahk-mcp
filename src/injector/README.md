# src/injector

## Overview
Architecture-matched Windows launcher and live-process injector compiled separately for x64 (`bin/ahk-mcp-inject-x64.exe`) and x86 (`bin/ahk-mcp-inject-x86.exe`). Reads a JSON launch/attach specification file, spawns a suspended AutoHotkey target or opens a running PID, injects the bitness-matched payload DLL (`ahk-mcp-payload-x64.dll` or `ahk-mcp-payload-x86.dll`), invokes exported `Start(ipc::InjectConfig*)`, and prints a single-line JSON status result to stdout.

## Interface
- `wmain(int argc, wchar_t **argv)` — parses `--spec <path>`, selects launch or attach mode, injects payload, and exits `0` on success (`2` spec/JSON/missing-pid error, `3` `OpenProcess`/`InspectFile`/bitness mismatch, `4` attach injection or launch spawn failure, `5` launch injection failure) `[injector.cpp:wmain]`, `[injector.cpp:--spec]`.
- Spec JSON schema read by `wmain`:
  - Shared fields mapped into `ipc::InjectConfig`: `mode` (`"attach"` sets `attach_mode = 1`, else `0`), `suppressAllDialogs`, `validateOnly`, `traceEnabled`, `traceCapacity`, `win32CategoriesMask`, `debugPort`, `installHooks`, `fastTraceBypass`, `pipeName`, `profilesDir`, `scriptPath` `[injector.cpp:wmain]`.
  - Attach mode (`mode == "attach"`): `pid` (DWORD) `[injector.cpp:wmain]`.
  - Launch mode (`mode != "attach"`): `target`, `cmdLine`, `cwd`, `desktop`, `stdInHandle`, `stdOutHandle`, `stdErrHandle`, `env` (JSON string map), `leaveSuspended` `[injector.cpp:wmain]`.
- `InjectAndStart(HANDLE process, DWORD pid, const std::wstring &payload_path, const ipc::InjectConfig &cfg, std::string &err_msg)` — injects payload DLL via remote `LoadLibraryW`, resolves target module base, writes remote `InjectConfig`, and calls remote `Start` `[injector.cpp:InjectAndStart]`.
- Stdout JSON protocol helpers: `WriteResult` (`{"ok":true,"pid":<pid>}`) and `WriteError` (`{"ok":false,"error":"<msg>"[,"win32Error":<code>]}`) `[injector.cpp:WriteResult]`, `[injector.cpp:WriteError]`.
- Internal helpers: `SelfExe`, `DirOf`, `ReadFileBytes`, `RemoteModule`, `CopyWStr` `[injector.cpp:SelfExe]`, `[injector.cpp:RemoteModule]`.

## Invariants
- Rejects spec files missing, unreadable, exceeding `16 * 1024 * 1024` bytes, or whose parsed JSON root is not an object (`spec.IsObject()`) `[injector.cpp:ReadFileBytes]`, `[injector.cpp:wmain]`.
- Enforces strict architecture parity: selects `ahk-mcp-payload-x64.dll` (`kSelfBits == 64`) or `ahk-mcp-payload-x86.dll` (`kSelfBits == 32`) next to `SelfExe()`, rejects attach targets where `pe::ProcessBitness(proc)` returns non-zero `!= kSelfBits`, and rejects launch targets where `pe::InspectFile` fails or `info.bits != kSelfBits` `[injector.cpp:wmain]`.
- Stamps `ipc::InjectConfig` with `magic = ipc::kInjectMagic` and `version = ipc::kInjectVersion`, and copies wide strings via `CopyWStr` with guaranteed NUL-termination `[injector.cpp:wmain]`, `[injector.cpp:CopyWStr]`.
- `InjectAndStart` requires the payload DLL to export `Start`, requires `RemoteModule` to locate the loaded DLL in the target process, waits up to `20000` ms per remote thread, requires `Start()` remote thread exit code `== 1`, and frees `remote_cfg` only after `Start()` returns `[injector.cpp:InjectAndStart]`.

## Side Effects
- Reads the spec JSON file from disk via `CreateFileW`/`ReadFile` and writes JSON status lines to `STD_OUTPUT_HANDLE` `[injector.cpp:ReadFileBytes]`, `[injector.cpp:WriteResult]`.
- In launch mode, applies `spec["env"]` pairs to the injector process environment via `SetEnvironmentVariableW` before spawning the suspended target via `isolation::SpawnProcessWithHandles`, then either resumes the primary thread (`ResumeThread` unless `leaveSuspended` is true) or terminates the child (`TerminateProcess(..., 1)`) if `InjectAndStart` fails `[injector.cpp:wmain]`.
- In attach mode, opens the target process with `OpenProcess(PROCESS_CREATE_THREAD | PROCESS_QUERY_INFORMATION | PROCESS_VM_OPERATION | PROCESS_VM_WRITE | PROCESS_VM_READ | SYNCHRONIZE, ...)` `[injector.cpp:wmain]`.
- Temporarily loads/frees the payload DLL inside the injector process (`LoadLibraryW`/`FreeLibrary`) to compute `Start` export RVA, allocates/writes/frees target virtual memory (`VirtualAllocEx`/`WriteProcessMemory`/`VirtualFreeEx`), takes module snapshots (`CreateToolhelp32Snapshot(TH32CS_SNAPMODULE, pid)`), and spawns two remote threads (`LoadLibraryW` and `Start`) in the target process `[injector.cpp:InjectAndStart]`, `[injector.cpp:RemoteModule]`.

## Verification
- Run: `python -I test\run.py`
