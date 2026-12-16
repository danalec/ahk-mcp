// In-process Vectored Exception Handler (VEH) crash telemetry & DR0-DR3 hardware watchpoints.

#pragma once

#include "../common/json.h"
#include "discovery.h"

#include <windows.h>
#include <cstdint>
#include <string>

namespace veh_guard {

using CrashCallback = void (*)(const json::Value &crash_report, void *ctx);

bool Initialize(const discovery::TargetLayout &layout, CrashCallback cb, void *ctx);
void Shutdown();

// Sets a hardware data watchpoint (DR0..DR3) on the AHK script's main OS thread.
// Either `address` > 0 OR `var_name` non-empty must be provided.
// `mode`: "write" (default) | "readwrite" | "exec"
// `size`: 1 | 2 | 4 | 8 (defaults to pointer size on var, 4/8 on addr)
json::Value SetWatchpoint(const discovery::TargetLayout &layout,
                          uint64_t address, const std::string &var_name,
                          int size, const std::string &mode,
                          bool pause_on_hit = false);

json::Value RemoveWatchpoint(int slot);

} // namespace veh_guard
