// Progressive Tool Discovery, Artifact Store, and DAG Pipeline tool handlers for ToolRegistry.

#include "tools_internal.h"

namespace hub {

using detail::ErrJson;

json::Value ToolRegistry::ToolToolSearch(const json::Value &args)
{
    if (!tool_index_)
        return ErrJson("ToolIndex not initialized");

    std::vector<IndexedTool> catalog;
    json::Value all = AllToolsList();
    if (const json::Value *arr = all.find("tools"))
    {
        for (const auto &t : arr->items)
        {
            const json::Value *nv = t.find("name");
            if (!nv)
                continue;
            IndexedTool it;
            it.name = nv->AsString();
            it.source = "builtin";
            it.exposure = (tool_profile_ == ToolProfile::Full || IsCompactCoreTool(it.name)) ? "direct" : "deferred";
            if (const json::Value *dv = t.find("description"))
                it.description = dv->AsString();
            if (const json::Value *sv = t.find("inputSchema"))
                it.input_schema = *sv;
            catalog.push_back(std::move(it));
        }
    }

    if (upstreams_)
    {
        for (const auto &um : upstreams_->AllToolsMeta())
        {
            IndexedTool it;
            it.name = um.exposed;
            it.source = um.upstream;
            it.exposure = um.exposure;
            if (const json::Value *dv = um.definition.find("description"))
                it.description = dv->AsString();
            if (const json::Value *sv = um.definition.find("inputSchema"))
                it.input_schema = *sv;
            catalog.push_back(std::move(it));
        }
    }

    tool_index_->Rebuild(std::move(catalog));
    return tool_index_->Search(args);
}

json::Value ToolRegistry::ToolToolCall(const json::Value &args)
{
    std::string name = args.find("name") ? args.find("name")->AsString() : std::string();
    if (name.empty())
        return ErrJson("'name' is required");
    if (name == "tool_call")
        return ErrJson("recursive 'tool_call' is forbidden");

    json::Value targs = json::Value::Object();
    if (const json::Value *av = args.find("arguments"))
    {
        if (!av->IsObject())
            return ErrJson("'arguments' must be an object");
        targs = *av;
    }
    return DispatchAnyTool(name, targs, 0);
}

json::Value ToolRegistry::ToolArtifactQuery(const json::Value &args)
{
    if (!artifacts_)
        return ErrJson("ArtifactStore not initialized");
    return artifacts_->Query(args);
}

json::Value ToolRegistry::ToolPipelineRun(const json::Value &args)
{
    if (!dag_)
        return ErrJson("DagExecutor not initialized");
    return dag_->Execute(
        args,
        [this](const std::string &tool, const json::Value &targs, DWORD timeout_ms) {
            return DispatchAnyTool(tool, targs, timeout_ms);
        },
        artifacts_);
}

} // namespace hub
