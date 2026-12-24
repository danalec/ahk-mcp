// Internal shared helpers across the split ToolRegistry translation units.

#pragma once

#include "tools.h"
#include "../common/encoding.h"

namespace hub {
namespace detail {

json::Value Prop(const char *type, const char *desc);
json::Value MakeTool(const char *name, const char *desc, json::Value props,
                     const std::vector<const char *> &required);
json::Value ErrJson(const std::string &msg);
uint32_t ParseWin32MaskArg(const json::Value *v);
bool ReadFileUtf8ForInline(const std::string &file_path, std::string &out_src);
json::Value FrameToJson(const DbgpStackFrame &f);
json::Value PropertyToJson(const DbgpProperty &p);
json::Value FormatCheckJson(const OneShotResult &r, const std::string &interp_name);
json::Value FormatUpstreamCallResult(const std::string &up, const std::string &tool, const json::Value &res);

} // namespace detail
} // namespace hub
