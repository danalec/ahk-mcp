// Unified Time-Travel Timeline & self-contained HTML / Speedscope exporter for ahk-mcp.exe.

#pragma once

#include "../common/json.h"
#include "session.h"

#include <cstddef>
#include <cstdint>
#include <memory>
#include <string>

namespace hub {

// Aggregates trace, hotspots, KeyHistory, dialogs, crashes, snapshots, and sources.
json::Value BuildUnifiedTimeline(const std::shared_ptr<DebugSession> &s,
                                 int64_t last_ms = 0,
                                 size_t max_events = 2000,
                                 bool include_sources = true);

bool ExportTraceHtml(const json::Value &bundle,
                     const std::string &out_path,
                     std::string &out_html,
                     std::string &out_err);

bool ExportTraceSpeedscope(const json::Value &bundle,
                           const std::string &out_path,
                           std::string &out_json,
                           std::string &out_err);

} // namespace hub
