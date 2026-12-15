// SPDX-License-Identifier: Apache-2.0
// MCP tool wrapper for clean-room source navigation.

#include "tools_internal.h"

namespace hub {

json::Value ToolRegistry::ToolNavigate(const json::Value &args)
{
    return lsp_.Navigate(args, security_.sanitize_env);
}

} // namespace hub
