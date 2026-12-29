// SPDX-License-Identifier: AGPL-3.0-only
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

std::string ToolTitle(const std::string &name);
json::Value ToolAnnotations(const std::string &name);
std::string ToolTaskSupport(const std::string &name);   // optional | forbidden
bool ToolHasOutputSchema(const std::string &name);
json::Value ToolOutputSchema(const std::string &name);

json::Value PromptsList();
json::Value PromptGet(const std::string &name, const json::Value &args);

json::Value ResourcesList(ToolRegistry &registry);
json::Value ResourceTemplates();
json::Value ResourceRead(const std::string &uri, ToolRegistry &registry);
bool ResourceExists(const std::string &uri, ToolRegistry &registry);

json::Value Complete(const json::Value &ref, const json::Value &argument,
                     ToolRegistry &registry);

class TaskManager {
public:
    using NotifyFn = std::function<void(const json::Value &task)>;
    using ExecuteFn = std::function<json::Value()>;

    TaskManager();
    ~TaskManager();
    void SetNotifier(NotifyFn fn);
    void SetLimits(int max_concurrent, int64_t default_ttl_ms, int64_t poll_interval_ms);

    json::Value Create(const std::string &tool_name, int64_t ttl_ms, ExecuteFn exec);
    json::Value Get(const std::string &task_id);
    json::Value List(const std::string &cursor);
    json::Value Cancel(const std::string &task_id);
    json::Value Result(const std::string &task_id);
    void Stop();

private:
    struct Impl;
    std::shared_ptr<Impl> impl_;
};

} // namespace hub
