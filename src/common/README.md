# src/common

## Overview
Shared C++17 static utility layer linked into `ahk-mcp.exe`, `ahk-mcp-launch-{x64|x86}.exe`, and `ahk-mcp-agent-{x64|x86}.dll`. Provides Win32 desktop and Job Object process isolation, UTF-8/CP_ACP encoding and Win32 argument quoting, AutoHotkey error/dialog text parsing, length-prefixed overlapped named-pipe IPC, a compact JSON parser/serializer, and PE/SHA-256 inspection.

## Interface
- `isolation::JobPolicy`, `isolation::ParseMemoryLimitSpec`, `isolation::ResolveElasticMemoryLimitBytes` — elastic RAM limit policy (`"auto"`, `"<N>%"`, `"<N>[K|M|G]"`, `"unlimited"`), active process cap (`32`), and Job UI restrictions `[desktop.h:JobPolicy]`, `[desktop.cpp:ResolveElasticMemoryLimitBytes]`.
- `isolation::IsSensitiveEnvName`, `isolation::BuildSanitizedEnvBlock` — filters sensitive environment tokens/API keys/secrets into a double-NUL UNICODE env block `[desktop.h:BuildSanitizedEnvBlock]`, `[desktop.cpp:IsSensitiveEnvName]`.
- `isolation::CreateLowIntegrityToken` — duplicates primary token lowered to Low Mandatory Integrity (`S-1-16-4096`) `[desktop.h:CreateLowIntegrityToken]`, `[desktop.cpp:CreateLowIntegrityToken]`.
- `isolation::ScopedDesktop` — RAII non-copyable isolated Win32 desktop wrapper (`Create(prefix, allow_low_integrity)` with `S:(ML;;;;;LW)` SACL when enabled, `Close`, `handle`, `name`) `[desktop.h:ScopedDesktop]`, `[desktop.cpp:ScopedDesktop::Create]`.
- `isolation::ScopedJob` — RAII non-copyable Win32 Job Object wrapper (`Create(JobPolicy)`, `Assign`, `TerminateAll`, `Close`, `QueryPeakMemory`, `applied_memory_limit`, `applied_process_limit`, `ui_restricted`, `handle`) `[desktop.h:ScopedJob]`, `[desktop.cpp:ScopedJob::Create]`.
- `isolation::SpawnProcessWithHandles` — spawns a child process attached to a target desktop with an explicit `PROC_THREAD_ATTRIBUTE_HANDLE_LIST` inherit set, optional sanitized environment block, and optional primary token `[desktop.h:SpawnProcessWithHandles]`, `[desktop.cpp:SpawnProcessWithHandles]`.
- `isolation::CountVisibleWindowsOnInteractiveDesktop` — counts visible top-level windows belonging to `pid` on the `"Default"` desktop `[desktop.h:CountVisibleWindowsOnInteractiveDesktop]`, `[desktop.cpp:CountVisibleWindowsOnInteractiveDesktop]`.
- `enc::WideToUtf8`, `enc::Utf8ToWide`, `enc::IsValidUtf8`, `enc::OutputToUtf8`, `enc::EnsureUtf8Bom`, `enc::QuoteWin32Arg`, `enc::ToLowerAscii` — UTF-8/UTF-16 transcoding, UTF-8 BOM normalization, MSVC CRT command-line quoting, and ASCII lowercasing `[encoding.h:WideToUtf8]`, `[encoding.cpp:OutputToUtf8]`, `[encoding.cpp:QuoteWin32Arg]`.
- `errparse::MessagesOf`, `errparse::ParseSingle`, `errparse::ParseStderr`, `errparse::ColumnOf`, `errparse::DiedOfAFault`, `errparse::CodeOf`, `errparse::FormatDialogAsStderr` (`ParsedMessage`, `LoadError`) — parses AutoHotkey `ErrorStdOut` streams, dialog bodies, column offsets, and NTSTATUS fault exit codes `[error_parse.h:LoadError]`, `[error_parse.cpp:ParseStderr]`, `[error_parse.cpp:FormatDialogAsStderr]`.
- `ipc::kInjectMagic` (`0x41484B4Du`), `ipc::kInjectVersion` (`1`), `ipc::kMaxFrameBytes` (`32u * 1024u * 1024u`), and `#pragma pack(push, 8)` struct `ipc::InjectConfig` `[ipc.h:InjectConfig]`, `[ipc.h:kMaxFrameBytes]`.
- `ipc::CreateNamedPipeServer`, `ipc::AcceptPipeClient`, `ipc::ConnectNamedPipeClient`, `ipc::WritePipeFrame`, `ipc::ReadPipeFrame` — length-prefixed overlapped named-pipe transport `[ipc.h:WritePipeFrame]`, `[ipc.cpp:CreateNamedPipeServer]`, `[ipc.cpp:ReadPipeFrame]`.
- `json::Value`, `json::Parse`, `json::ExtractRawId`, `json::Dump`, `json::DumpPretty`, `json::Quote`, `json::AppendUtf8` — DOM value type (`Null`, `Bool`, `Number`, `String`, `Array`, `Object`), parser, raw JSON-RPC `"id"` extractor, and compact/pretty serializers `[json.h:Value]`, `[json.cpp:Parse]`, `[json.cpp:ExtractRawId]`, `[json.cpp:Dump]`, `[json.cpp:DumpPretty]`.
- `pe::Info`, `pe::InspectFile`, `pe::FileVersionOf`, `pe::Sha256OfFile`, `pe::ProcessBitness` — PE32/PE32+ header, VS_FIXEDFILEINFO version, Windows CNG SHA-256, and live process bitness inspection `[pe_info.h:Info]`, `[pe_info.cpp:InspectFile]`, `[pe_info.cpp:ProcessBitness]`.

## Invariants
- `ScopedDesktop::Create` retries up to 8 generated names using `InterlockedIncrement(&g_desk_seq)` and verifies the name does not already exist (`OpenDesktopW`) before calling `CreateDesktopW` `[desktop.cpp:ScopedDesktop::Create]`.
- `ScopedJob::Create` enforces `JOB_OBJECT_LIMIT_KILL_ON_JOB_CLOSE` and closes the handle on failure; `ScopedJob::Assign` requires non-null `job_` and `process` `[desktop.cpp:ScopedJob::Create]`, `[desktop.cpp:ScopedJob::Assign]`.
- `SpawnProcessWithHandles` deduplicates valid handles into `PROC_THREAD_ATTRIBUTE_HANDLE_LIST`, enables `bInheritHandles` only when non-empty, and launches with `STARTF_USESTDHANDLES | STARTF_USESHOWWINDOW` (`SW_HIDE`) `[desktop.cpp:SpawnProcessWithHandles]`.
- `enc::OutputToUtf8` leaves empty or `MB_ERR_INVALID_CHARS`-valid UTF-8 untouched and falls back to `CP_ACP`; `EnsureUtf8Bom` prepends `0xEF 0xBB 0xBF` only if absent `[encoding.cpp:IsValidUtf8]`, `[encoding.cpp:OutputToUtf8]`, `[encoding.cpp:EnsureUtf8Bom]`.
- `errparse::DiedOfAFault` returns `true` iff `code >= 0x80000000u`; `ParseStderr` records all warnings and keeps the first non-warning message `[error_parse.cpp:DiedOfAFault]`, `[error_parse.cpp:ParseStderr]`.
- Pipe frames carry a 4-byte `uint32_t` length bounded by `kMaxFrameBytes` (32 MiB), chunk overlapped I/O at `0x100000` bytes (1 MiB), reject invalid handles, and cancel pending reads cleanly via `CancelIoEx` when `cancel_event` fires `[ipc.cpp:WritePipeFrame]`, `[ipc.cpp:ReadPipeFrame]`, `[ipc.cpp:WriteExact]`, `[ipc.cpp:ReadExact]`.
- `json::Parse` rejects trailing non-whitespace bytes, unescaped control characters (`< 0x20`), invalid escapes, and nesting deeper than `kMaxDepth` (`96`); `Dump` serializes non-finite doubles as `"null"` `[json.cpp:Parse]`, `[json.cpp:read_string]`, `[json.cpp:kMaxDepth]`, `[json.cpp:dump_into]`.
- `pe::InspectFile` requires `IMAGE_DOS_SIGNATURE` and `IMAGE_NT_SIGNATURE` and accepts only `IMAGE_FILE_MACHINE_AMD64` (`bits = 64`) or `IMAGE_FILE_MACHINE_I386` (`bits = 32`); `ProcessBitness` prefers `IsWow64Process2` with fallback to `IsWow64Process` `[pe_info.cpp:InspectFile]`, `[pe_info.cpp:ProcessBitness]`.

## Side Effects
- `ScopedDesktop` creates/closes Win32 desktops (`CreateDesktopW`, `OpenDesktopW`, `CloseDesktop`) and mutates `g_desk_seq`; `CountVisibleWindowsOnInteractiveDesktop` enumerates windows on `"Default"` `[desktop.cpp:ScopedDesktop::Create]`, `[desktop.cpp:CountVisibleWindowsOnInteractiveDesktop]`.
- `ScopedJob` creates, assigns to, terminates, and closes kernel Job Objects, terminating assigned child processes on close `[desktop.cpp:ScopedJob::Create]`, `[desktop.cpp:ScopedJob::TerminateAll]`, `[desktop.cpp:ScopedJob::Close]`.
- `SpawnProcessWithHandles` creates child OS processes via `CreateProcessW` `[desktop.cpp:SpawnProcessWithHandles]`.
- `GetThreadIoEvent` allocates a process-global TLS index via `TlsAlloc` and caches one manual-reset Win32 Event handle per calling thread (reused without closing on thread exit) `[ipc.cpp:GetThreadIoEvent]`, `[ipc.cpp:g_io_ev_tls]`.
- IPC helpers create/accept/connect kernel named pipes (`CreateNamedPipeW`, `ConnectNamedPipe`, `CreateFileW`, `WaitNamedPipeW`, `CancelIoEx`) and perform overlapped `WriteFile`/`ReadFile` I/O `[ipc.cpp:CreateNamedPipeServer]`, `[ipc.cpp:AcceptPipeClient]`, `[ipc.cpp:ConnectNamedPipeClient]`.
- `json::read_number` resets thread-local `errno = 0` before `std::strtoll` `[json.cpp:read_number]`.
- `pe::InspectFile`, `pe::FileVersionOf`, and `pe::Sha256OfFile` open and read PE binaries from disk and invoke `BCryptOpenAlgorithmProvider`/`BCryptCreateHash` CNG APIs `[pe_info.cpp:InspectFile]`, `[pe_info.cpp:Sha256OfFile]`.

## Verification
- Run: `python -I test\run.py`
