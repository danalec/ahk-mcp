// SPDX-License-Identifier: Apache-2.0
// MCP protocol extensions: tool metadata (annotations/title/outputSchema/
// taskSupport), prompts, resources, completion, and async tasks.
// Written from the MCP specification (2025-03-26 / 2025-06-18 / 2025-11-25).

#pragma once

#include "../common/json.h"
#include <functional>
#include <memory>
#include <string>

namespace hub {

class ToolRegistry;

// ---- tool metadata ----------------------------------------------------------
std::string ToolTitle(const std::string &name);
json::Value ToolAnnotations(const std::string &name);
std::string ToolTaskSupport(const std::string &name);   // optional | forbidden
bool ToolHasOutputSchema(const std::string &name);
json::Value ToolOutputSchema(const std::string &name);  // null when none

// ---- prompts ----------------------------------------------------------------
json::Value PromptsList();
json::Value PromptGet(const std::string &name, const json::Value &args);

// ---- resources --------------------------------------------------------------
json::Value ResourcesList(ToolRegistry &registry);
json::Value ResourceTemplates();
json::Value ResourceRead(const std::string &uri, ToolRegistry &registry);
bool ResourceExists(const std::string &uri, ToolRegistry &registry);

// ---- completion -------------------------------------------------------------
json::Value Complete(const json::Value &ref, const json::Value &argument,
                     ToolRegistry &registry);

// ---- async tasks (2025-11-25) ----------------------------------------------
class TaskManager {
public:
    using NotifyFn = std::function<void(const json::Value &task)>;
    using ExecuteFn = std::function<json::Value()>;

    TaskManager();
    ~TaskManager();
    void SetNotifier(NotifyFn fn);
    void SetLimits(int max_concurrent, int64_t default_ttl_ms, int64_t poll_interval_ms);

    // Returns CreateTaskResult {task:{...}}; on limit rejection returns {error:...}.
    json::Value Create(const std::string &tool_name, int64_t ttl_ms, ExecuteFn exec);
    json::Value Get(const std::string &task_id);          // Task or {error}
    json::Value List(const std::string &cursor);          // {tasks, nextCursor?}
    json::Value Cancel(const std::string &task_id);       // Task or {error}
    json::Value Result(const std::string &task_id);       // blocks; CallToolResult+_meta or {error}
    void Stop();

private:
    struct Impl;
    std::shared_ptr<Impl> impl_;
};

} // namespace hub
