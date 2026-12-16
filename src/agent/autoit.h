// In-process backend for unmodified AutoIt v3 targets (AutoIt3_x64.exe / AutoIt3.exe).
//
// Mirrors the AutoHotkey agent contract (Start -> discovery -> pipe hello -> RPC)
// but uses AutoIt-specific clean-room discovery: the interpreter keeps a global
// script object, a hidden "AutoIt v3" window whose WndProc pumps the main thread,
// and a built-in `Execute` code path (parse a string into a line, then run it).
//
// Layout is pinned by SHA-256 for the verified AutoIt 3.3.18.0 x64 binary; unknown
// builds degrade gracefully (dialog shield + module/memory inspection still work,
// eval/trace are reported unavailable rather than guessed).

#pragma once

#include "../common/ipc.h"
#include "../common/json.h"
#include "../common/pe_info.h"
#include "discovery.h"

#include <windows.h>
#include <cstdint>
#include <string>
#include <vector>

namespace autoit {

// Clean-room discovered layout for the host AutoIt module (VA in current process).
struct Layout {
    BYTE *base = nullptr;
    size_t image_size = 0;
    bool matched = false;          // SHA-256 pinned layout recognised
    std::string version;

    void *g_script = nullptr;      // global AutoIt_Script object (this)
    void **p_hidden_hwnd = nullptr;// &global hidden "AutoIt v3" HWND
    void *fn_parse = nullptr;      // int(script, 0, wchar_t* line, void* out_line)
    void *fn_exec = nullptr;       // int(result_var, line, flags, ctx, -1)
    void *fn_execute = nullptr;    // built-in Execute handler
    void *fn_var_coerce = nullptr; // coerce a Var to string in place
    void *line_marker = nullptr;   // empty-line sentinel used by Execute
    void *empty_string = nullptr;  // empty-string sentinel
};

// True when the host PE is an AutoIt v3 interpreter (by name / version / strings).
bool Detect(const pe::Info &pe, const std::wstring &exe_path);

// Discover layout, install the dialog shield + hidden-window safepoint, and run an
// eval self-test. Populates `caps` (eval only when the self-test passes).
bool Initialize(const ipc::AgentConfig &cfg, const pe::Info &pe,
                discovery::Capabilities &caps);
void Shutdown();

const Layout &GetLayout();
bool IsInitialized();

// Main-thread evaluation of an AutoIt expression / statement string.
json::Value Eval(const std::string &expr, bool defer);
json::Value Call(const std::string &func, const std::vector<json::Value> &args, bool defer);
bool CollectDeferred(int64_t ticket, json::Value &out);

// Inspection helpers (reuse generic memory/module inspection where possible).
json::Value RuntimeInspect(const std::string &aspect);
json::Value SymbolsList();

// Per-line flight recorder fed by the DR0 executor breakpoint.
json::Value TraceControl(bool enabled, bool clear);
json::Value TraceRead(uint64_t since_seq, size_t max_events);

// Interactive debugger (DR0 line boundary): breakpoints, pause/continue/step.
json::Value BreakpointSet(uint32_t line);
json::Value BreakpointRemove(int id);
json::Value BreakpointList();
json::Value Pause();
json::Value Continue();
json::Value Step();
bool IsPaused();
uint32_t PausedLine();

// Data watchpoints (DR1..DR3).
json::Value WatchpointSet(uint64_t address, int size, const std::string &mode);
json::Value WatchpointRemove(int slot);
json::Value WatchpointStatus();

} // namespace autoit
