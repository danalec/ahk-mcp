// In-process backend for unmodified Keysharp targets (Keysharp.exe).
// Bridges into the running CLR via hostfxr (.NET 10 no longer exports CLRCreateInstance;
// hostfxr_initialize_for_runtime_config yields Success_HostAlreadyInitialized).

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
    bool bridge_loaded = false;
    bool bridge_ready = false;
    std::string bridge_error;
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

json::Value KeyHistoryJson(uint64_t since_seq, size_t max_events,
                           const std::string &filter_key, const std::string &filter_type);
void ClearKeyHistory();
bool HasObserverHook();
bool RunOnMainThread(void (*fn)(void *), void *ctx, DWORD timeout_ms);

json::Value LineTraceJson(uint64_t since_seq, size_t max_events);
void ClearLineTrace();

json::Value ModulesList();
json::Value ProfileJson();

bool ResolveWatchpointAddr(const std::string &var, uint64_t &addr, int &size);

} // namespace keysharp
