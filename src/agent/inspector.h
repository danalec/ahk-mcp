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

HWND FindMainWindow(DWORD *out_main_tid = nullptr);
// Uses WndProc when idle/sleeping or the PreExecLine safepoint when running hot.
bool RunOnMainThread(tracer::SafepointFn fn, void *ctx, DWORD timeout_ms = 2000);
json::Value LiveAttachConnect(uint16_t port);

json::Value EnumerateSymbols(const discovery::TargetLayout &layout);
json::Value InspectRuntime(const discovery::TargetLayout &layout,
                           const std::string &aspect,
                           const std::vector<json::Value> &dialogs);
json::Value InspectGuiWindows(HWND filter_hwnd,
                              bool include_controls,
                              const std::vector<json::Value> &dialogs);

IDispatch *FindCallableByName(const discovery::TargetLayout &layout, const std::string &name);
bool ReadVariableValue(const discovery::TargetLayout &layout, const std::string &name,
                       json::Value &out_val);
bool ReadVariableOrObject(const discovery::TargetLayout &layout, const std::string &name,
                          json::Value &out_val, IDispatch *&out_disp);

json::Value ReadMemory(uint64_t address, size_t size, const std::string &format);
json::Value ListModules(const discovery::TargetLayout &layout);

struct SafepointTicketResult {
    bool completed = false;
    json::Value payload;
};

int64_t AllocateSafepointTicket();
void EnqueueAllocatedSafepoint(int64_t ticket, tracer::SafepointFn fn, void *ctx);
int64_t QueueDeferredSafepoint(tracer::SafepointFn fn, void *ctx);
bool TryCollectDeferredSafepoint(int64_t ticket, json::Value &out_val);

} // namespace inspector
