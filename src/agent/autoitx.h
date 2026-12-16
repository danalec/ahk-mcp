// AutoItX automation bridge (AutoItX3_x64.dll / AutoItX3.dll).
//
// AutoItX is the DLL form of the AutoIt engine: it exports a stable C automation
// API (AU3_*) rather than running a script loop. This module loads the real DLL
// in-process and exposes a curated, explicitly-typed subset of those exports as
// MCP-callable functions. Each export is invoked through its exact WINAPI
// prototype (no generic dispatcher) so the x86 stdcall stack cleanup stays
// correct. Out-string buffers (nBufSize) are allocated and marshalled here.
#pragma once

#include "../common/ipc.h"
#include "../common/json.h"
#include "discovery.h"

namespace autoitx {

// True when an AutoItX module is loaded in this process (the host loaded it).
bool Detect();

// Resolve the curated AU3_* export table from the loaded AutoItX module.
bool Initialize(const ipc::AgentConfig &cfg, discovery::Capabilities &caps);

// Call AU3_Init on the calling thread. AutoItX keeps per-thread engine state, so
// this must run on the same thread that later serves the AU3_* calls (the IPC
// thread); calling it from a different thread leaves clipboard etc. unusable.
void InitEngine();

void Shutdown();
bool IsInitialized();

// Invoke a curated AU3_* function by name with JSON args; returns {ok,result,...}.
json::Value Call(const std::string &func, const std::vector<json::Value> &args);

// Evaluate a numeric expression (e.g. "2 + 3*4") using the native AutoIt term
// parser plus operator precedence. Returns {ok,result} with the value as a string.
json::Value Eval(const std::string &expr);

// Runtime summary for an AutoItX session (evalReady, module, automation count).
json::Value RuntimeInspect();

// List the curated functions available in this build (name + arity + signature).
json::Value List();

} // namespace autoitx
