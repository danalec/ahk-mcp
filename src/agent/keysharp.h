// In-process backend for unmodified Keysharp targets (Keysharp.exe, the C#
// AutoHotkey v2 implementation).
//
// Mirrors the AutoHotkey/AutoIt agent contract (Start -> discovery -> pipe hello
// -> RPC) but bridges into the CLR instead of hooking native interpreter code:
// the agent loads keysharp-bridge (a managed assembly shipped beside this DLL)
// through hostfxr's load_assembly_and_get_function_pointer, and the bridge
// reflects over Script.TheScript. Breakpoints/stepping/variables are served by
// Keysharp's own DBGp interface (/Debug), which the hub drives directly; this
// backend adds runtime inspection, symbols and the dialog shield on top.
//
// Verified against Keysharp 0.0.0.19 (Debug, net10.0-windows) on .NET 10:
// coreclr no longer exports CLRCreateInstance, so the legacy mscoree path is
// dead; hostfxr_initialize_for_runtime_config returns Success_HostAlreadyInitialized
// (1) for the running runtime and its load_assembly delegate accepts the bridge.

#pragma once

#include "../common/ipc.h"
#include "../common/json.h"
#include "../common/pe_info.h"
#include "discovery.h"

#include <windows.h>
#include <cstdint>
#include <string>
#include <vector>

namespace keysharp {

struct Layout {
    BYTE *base = nullptr;
    size_t image_size = 0;
    std::string version;
    bool bridge_loaded = false;   // managed bridge assembly executed in-process
    bool bridge_ready = false;    // bridge connected back and passed the ping self-test
    std::string bridge_error;     // why the bridge is unavailable, when it is
};

// True when the host PE is the Keysharp launcher (by name).
bool Detect(const pe::Info &pe, const std::wstring &exe_path);

// Start the CLR bridge bootstrap (async: the CLR and Script.TheScript appear
// only after the apphost starts and the script compiles). Populates `caps`.
bool Initialize(const ipc::AgentConfig &cfg, const pe::Info &pe,
                discovery::Capabilities &caps);
void Shutdown();

const Layout &GetLayout();
bool IsInitialized();

// Expression eval / builtin calls, served by the managed bridge: it runtime-imports
// an expression thunk reopening __Main (reads the script's live globals) and invokes
// the lowered FN_ method on the script thread (inline while stopped at a breakpoint).
json::Value Eval(const std::string &expr, bool defer);
json::Value Call(const std::string &func, const std::vector<json::Value> &args, bool defer);
bool CollectDeferred(int64_t ticket, json::Value &out);

json::Value RuntimeInspect(const std::string &aspect);
json::Value SymbolsList();

// Key tracking: unifies Keysharp inline user32 hooks in key_tracker with a passive
// WH_KEYBOARD_LL observer (when block_hooks is false) and UI-thread runner.
json::Value KeyHistoryJson(uint64_t since_seq, size_t max_events,
                           const std::string &filter_key, const std::string &filter_type);
void ClearKeyHistory();
bool HasObserverHook();
bool RunOnMainThread(void (*fn)(void *), void *ctx, DWORD timeout_ms);

// Managed line trace: inline hook of the current executable checkpoint body
// (DebugSession.OnCheckpoint when a debugger is attached, DebugCheckpoint.Hit
// otherwise), resolved through the precode/stub chain and re-hooked on tier promotion.
json::Value LineTraceJson(uint64_t since_seq, size_t max_events);
void ClearLineTrace();

// Loaded modules (native snapshot + managed assemblies) and trace hotspots.
json::Value ModulesList();
json::Value ProfileJson();

// Resolve a script global name to its managed static-field address for a watchpoint.
bool ResolveWatchpointAddr(const std::string &var, uint64_t &addr, int &size);

} // namespace keysharp
