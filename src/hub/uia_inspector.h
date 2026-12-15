// SPDX-License-Identifier: Apache-2.0
// Read-only UI Automation inspector (native COM client) for ahk-mcp.exe.

#pragma once

#include "../common/json.h"
#include <string>

namespace hub {

// Six read-only inspection operations over the live UI Automation tree.
// Never invokes a control pattern and never sends input to a target app;
// the only window created is our own click-through highlight overlay.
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
