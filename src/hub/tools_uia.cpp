// SPDX-License-Identifier: AGPL-3.0-only
// MCP tool wrappers for the read-only UIA inspector.

#include "tools_internal.h"

namespace hub {

json::Value ToolRegistry::ToolUiaWindows(const json::Value &args)
{
    return uia_.Windows(args);
}

json::Value ToolRegistry::ToolUiaTree(const json::Value &args)
{
    return uia_.Tree(args);
}

json::Value ToolRegistry::ToolUiaFind(const json::Value &args)
{
    return uia_.Find(args);
}

json::Value ToolRegistry::ToolUiaElement(const json::Value &args)
{
    return uia_.Element(args);
}

json::Value ToolRegistry::ToolUiaUnderCursor(const json::Value &args)
{
    return uia_.UnderCursor(args);
}

json::Value ToolRegistry::ToolUiaHighlight(const json::Value &args)
{
    return uia_.Highlight(args);
}

} // namespace hub
