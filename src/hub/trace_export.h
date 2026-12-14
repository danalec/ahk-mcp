// Unified Time-Travel Timeline & self-contained HTML / Speedscope exporter for ahk-mcp.exe.

#pragma once

#include "../common/json.h"
#include "session.h"

#include <cstddef>
#include <cstdint>
#include <memory>
#include <string>

namespace hub {

// Aggregates execution trace, profiler hotspots, KeyHistory events, suppressed dialogs,
// crash telemetry, saved time-travel snapshots, and referenced AHK source files into a
// single chronological bundle. If `last_ms > 0`, slices the final `last_ms` milliseconds.
json::Value BuildUnifiedTimeline(const std::shared_ptr<DebugSession> &s,
                                 int64_t last_ms = 0,
                                 size_t max_events = 2000,
                                 bool include_sources = true);

// Generates a 100% offline self-contained interactive HTML Time-Travel & Flamegraph viewer.
// When `out_path` is non-empty, writes the HTML file to disk (creating parent directories).
bool ExportTraceHtml(const json::Value &bundle,
                     const std::string &out_path,
                     std::string &out_html,
                     std::string &out_err);

// Generates Speedscope JSON (`evented` profile in microseconds) for speedscope.app / local viewers.
// When `out_path` is non-empty, writes the JSON file to disk (creating parent directories).
bool ExportTraceSpeedscope(const json::Value &bundle,
                           const std::string &out_path,
                           std::string &out_json,
                           std::string &out_err);

} // namespace hub
