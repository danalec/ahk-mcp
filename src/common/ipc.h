// ABI-safe AgentConfig POD and full-duplex framed named-pipe IPC protocol
// shared between ahk-mcp.exe, ahk-mcp-launch-{x64|x86}.exe, and agent DLLs.

#pragma once

#include <windows.h>
#include <cstdint>
#include <string>

namespace ipc {

constexpr uint32_t kAgentMagic = 0x41484B4Du; // 'AHKM'
constexpr uint32_t kAgentVersion = 1;
constexpr uint32_t kMaxFrameBytes = 32u * 1024u * 1024u;

#pragma pack(push, 8)
struct AgentConfig {
    uint32_t magic;
    uint32_t version;
    uint32_t attach_mode;          // 0 = launch-suspended, 1 = live-attach
    uint32_t suppress_all_dialogs; // 1 = headless (intercept all dialogs), 0 = interpreter dialogs only
    uint32_t validate_only;        // 1 = intercept post-load and exit 0 (v1/H-v2 check)
    uint32_t trace_enabled;        // 1 = enable PreExecLine/LeaveFunction/PreThrow ring trace
    uint32_t trace_capacity;       // ring buffer event slots (0 = default 262144)
    uint32_t debug_port;           // loopback DBGp port (0 = none)
    uint32_t install_hooks;        // 1 = install IAT shield + VEH + discovery/tracer hooks
    uint32_t fast_trace_bypass;    // 1 = fast-bypass PreExecLine Winsock polling (one-shot trace)
    uint32_t win32_categories_mask; // bitmask: 1=file, 2=window, 4=registry, 8=dll, 16=process, 32=com
    uint32_t render_gui;           // 0 = memory-only GUI (suppress ShowWindow/WS_VISIBLE), 1 = render GUIs normally
    uint32_t block_hooks;          // 1 = virtualize WH_KEYBOARD_LL/WH_MOUSE_LL/RegisterHotKey (key_history still captured)
    uint32_t autoitx_host;         // 1 = host loaded AutoItX (automation bridge), not a script interpreter
    wchar_t pipe_name[128];        // \\.\pipe\ahk-mcp-...
    wchar_t profiles_dir[512];     // directory containing *.json Tier-1 profiles
    wchar_t script_path[512];      // primary script path for reporting
};
#pragma pack(pop)

// Full-duplex overlapped pipe read/write (safe for concurrent reader + writer threads).
bool WritePipeFrame(HANDLE pipe, const std::string &payload,
                    DWORD timeout_ms = 10000, HANDLE cancel_event = nullptr);
bool ReadPipeFrame(HANDLE pipe, std::string &out, HANDLE cancel_event = nullptr);

// Creates a duplex overlapped pipe server instance.
HANDLE CreateNamedPipeServer(const std::wstring &pipe_name);

// Waits up to `timeout_ms` for the payload client to connect to the pipe server.
bool AcceptPipeClient(HANDLE pipe_server, DWORD timeout_ms);

// Connects as a full-duplex overlapped client to an existing named pipe server.
HANDLE ConnectNamedPipeClient(const std::wstring &pipe_name, DWORD timeout_ms = 5000);

} // namespace ipc
