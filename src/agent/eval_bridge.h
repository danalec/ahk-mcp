// Safe in-process expression evaluator and COM/IDispatch function caller.

#pragma once

#include "../common/json.h"
#include "discovery.h"

#include <string>
#include <vector>

namespace eval_bridge {

// Evaluates an expression or variable name on the target's main thread safepoint.
// Returns {ok: true, value: ..., type: ...} or {ok: false, error: ...}.
json::Value EvalOnMainThread(const discovery::TargetLayout &layout, const std::string &expr,
                             bool defer_if_paused = false, int64_t *out_ticket = nullptr);

// Invokes a script user-defined or built-in function on the main thread via IDispatch::Invoke.
json::Value CallOnMainThread(const discovery::TargetLayout &layout, const std::string &func_name,
                             const std::vector<json::Value> &args,
                             bool defer_if_paused = false, int64_t *out_ticket = nullptr);

// Collects the result of a deferred call/eval after Hub wakes paused DBGp thread with "status".
bool CollectDeferred(int64_t ticket, json::Value &out_result);

} // namespace eval_bridge
