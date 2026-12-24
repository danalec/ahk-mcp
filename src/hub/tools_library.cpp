// SPDX-License-Identifier: AGPL-3.0-only
// MCP tool wrappers for the AutoHotkey library catalog.

#include "tools_internal.h"

namespace hub {

json::Value ToolRegistry::ToolLibraryList(const json::Value &args)
{
    return libs_.List(args);
}

json::Value ToolRegistry::ToolLibraryInfo(const json::Value &args)
{
    return libs_.Info(args);
}

json::Value ToolRegistry::ToolLibrarySearch(const json::Value &args)
{
    return libs_.Search(args);
}

json::Value ToolRegistry::ToolLibraryImport(const json::Value &args)
{
    return libs_.Import(args);
}

} // namespace hub
