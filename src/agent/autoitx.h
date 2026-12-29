// AutoItX automation bridge (AutoItX3_x64.dll / AutoItX3.dll).
// Each AU3_* export is called via its exact WINAPI prototype for x86 stdcall stack safety.
#pragma once

#include "../common/ipc.h"
#include "../common/json.h"
#include "discovery.h"

namespace autoitx {

bool Detect();
bool Initialize(const ipc::AgentConfig &cfg, discovery::Capabilities &caps);

// AutoItX keeps per-thread engine state: call on the same thread that serves AU3_* calls.
void InitEngine();

void Shutdown();
bool IsInitialized();

json::Value Call(const std::string &func, const std::vector<json::Value> &args);
json::Value Eval(const std::string &expr);
json::Value RuntimeInspect();
json::Value List();

} // namespace autoitx
