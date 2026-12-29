// Safe in-process expression evaluator and COM/IDispatch function caller.

#pragma once

#include "../common/json.h"
#include "discovery.h"

#include <string>
#include <vector>

namespace eval_bridge {

json::Value EvalOnMainThread(const discovery::TargetLayout &layout, const std::string &expr,
                             bool defer_if_paused = false, int64_t *out_ticket = nullptr);

json::Value CallOnMainThread(const discovery::TargetLayout &layout, const std::string &func_name,
                             const std::vector<json::Value> &args,
                             bool defer_if_paused = false, int64_t *out_ticket = nullptr);

bool CollectDeferred(int64_t ticket, json::Value &out_result);

} // namespace eval_bridge
