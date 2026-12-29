// SPDX-License-Identifier: AGPL-3.0-only
// Declarative DAG Executor & Preset Pipeline runner for ahk-mcp.exe.

#pragma once

#include "../common/json.h"
#include "artifact_store.h"

#include <windows.h>
#include <functional>
#include <map>
#include <mutex>
#include <string>
#include <vector>

namespace hub {

class DagExecutor {
public:
    using ToolInvoker = std::function<json::Value(const std::string &tool, const json::Value &args, DWORD timeout_ms)>;

    static constexpr size_t kMaxNodes = 32;
    static constexpr int kDefaultConcurrency = 4;
    static constexpr int kMaxConcurrency = 8;

    void SetPresets(const json::Value &pipelines_obj);
    json::Value ListPresets() const;

    // Validates and executes a declarative DAG pipeline (or named preset).
    json::Value Execute(const json::Value &args, const ToolInvoker &invoker, ArtifactStore *artifacts) const;

private:
    mutable std::mutex presets_mu_;
    std::map<std::string, json::Value> presets_;
};

} // namespace hub
