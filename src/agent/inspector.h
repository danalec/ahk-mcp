// In-process runtime & symbol inspector, main-thread safepoint dispatcher,
// and live-attach / atomic-detach coordinator.

#pragma once

#include "../common/json.h"
#include "discovery.h"
#include "tracer.h"

#include <windows.h>
#include <oaidl.h>
#include <cstdint>
#include <string>
#include <vector>

namespace inspector {

bool Initialize(const discovery::TargetLayout &layout);
void Shutdown();

// Locates the target process's hidden "AutoHotkey" main window (desktop-independent).
HWND FindMainWindow(DWORD *out_main_tid = nullptr);

// Dispatches `fn(ctx)` synchronously on the AHK script's main OS thread
// (using WndProc message when idle/sleeping or PreExecLine safepoint when running hot).
bool RunOnMainThread(tracer::SafepointFn fn, void *ctx, DWORD timeout_ms = 2000);

// Arms/executes an async DBGp Connect("127.0.0.1", port) via AHK_ATTACH_DEBUGGER.
json::Value LiveAttachConnect(uint16_t port);

// Enumerates loaded source files, global variables, discovered functions, and executed lines.
json::Value EnumerateSymbols(const discovery::TargetLayout &layout);

// Inspects live runtime aspects: all|threads|hotkeys|timers|messages|guis|key_history|list_lines|dialogs
json::Value InspectRuntime(const discovery::TargetLayout &layout,
                           const std::string &aspect,
                           const std::vector<json::Value> &dialogs);

// Lists script GUI windows and optionally enumerates child controls from memory without rendering.
json::Value InspectGuiWindows(HWND filter_hwnd,
                              bool include_controls,
                              const std::vector<json::Value> &dialogs);

// Resolves a callable function IDispatch* (UserFunc / BuiltInFunc) by name.
IDispatch *FindCallableByName(const discovery::TargetLayout &layout, const std::string &name);

// Reads a scalar global/built-in variable by name (int64, double, string, or object preview).
bool ReadVariableValue(const discovery::TargetLayout &layout, const std::string &name,
                       json::Value &out_val);

// Reads a variable plus its raw IDispatch* pointer if the value is an AHK object.
bool ReadVariableOrObject(const discovery::TargetLayout &layout, const std::string &name,
                          json::Value &out_val, IDispatch *&out_disp);

// Safe read-only memory dump and loaded module/layout inspection.
json::Value ReadMemory(uint64_t address, size_t size, const std::string &format);
json::Value ListModules(const discovery::TargetLayout &layout);

// Queued safepoint tickets for non-blocking paused DBGp execution.
struct SafepointTicketResult {
    bool completed = false;
    json::Value payload;
};

int64_t AllocateSafepointTicket();
void EnqueueAllocatedSafepoint(int64_t ticket, tracer::SafepointFn fn, void *ctx);
int64_t QueueDeferredSafepoint(tracer::SafepointFn fn, void *ctx);
bool TryCollectDeferredSafepoint(int64_t ticket, json::Value &out_val);

} // namespace inspector
