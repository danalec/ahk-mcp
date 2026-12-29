// In-process backend for unmodified AutoIt v3 targets (AutoIt3_x64.exe / AutoIt3.exe).
// Layouts are pinned by SHA-256; unknown builds degrade to shield + memory/module inspection.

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

struct Layout {
    BYTE *base = nullptr;
    size_t image_size = 0;
    bool matched = false;
    std::string version;

    void *g_script = nullptr;
    void **p_hidden_hwnd = nullptr;
    void *fn_parse = nullptr;
    void *fn_exec = nullptr;
    void *fn_execute = nullptr;
    void *fn_var_coerce = nullptr;
    void *line_marker = nullptr;
    void *empty_string = nullptr;
};

bool Detect(const pe::Info &pe, const std::wstring &exe_path);
bool Initialize(const ipc::AgentConfig &cfg, const pe::Info &pe,
                discovery::Capabilities &caps);
void Shutdown();

const Layout &GetLayout();
bool IsInitialized();

json::Value Eval(const std::string &expr, bool defer);
json::Value Call(const std::string &func, const std::vector<json::Value> &args, bool defer);
bool CollectDeferred(int64_t ticket, json::Value &out);

json::Value RuntimeInspect(const std::string &aspect);
json::Value SymbolsList();

json::Value TraceControl(bool enabled, bool clear);
json::Value TraceRead(uint64_t since_seq, size_t max_events);

json::Value BreakpointSet(uint32_t line);
json::Value BreakpointRemove(int id);
json::Value BreakpointList();
json::Value Pause();
json::Value Continue();
json::Value Step();
bool IsPaused();
uint32_t PausedLine();

json::Value WatchpointSet(uint64_t address, int size, const std::string &mode);
json::Value WatchpointRemove(int slot);
json::Value WatchpointStatus();

} // namespace autoit
