// SPDX-License-Identifier: AGPL-3.0-only
// Read-only UI Automation inspector (native COM client) for ahk-mcp.exe.

#pragma once

#include "../common/json.h"
#include <string>

namespace hub {

class UiaInspector {
public:
    json::Value Windows(const json::Value &args);
    json::Value Tree(const json::Value &args);
    json::Value Find(const json::Value &args);
    json::Value Element(const json::Value &args);
    json::Value UnderCursor(const json::Value &args);
    json::Value Highlight(const json::Value &args);
};

} // namespace hub
