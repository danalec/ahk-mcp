// MCP tool schemas and dispatchers for ahk-mcp.exe.

#include "tools_internal.h"
#include "protocol_ext.h"

namespace hub {

namespace detail {

json::Value Prop(const char *type, const char *desc)
{
    json::Value p = json::Value::Object();
    p.Set("type", json::Value::String(type));
    p.Set("description", json::Value::String(desc));
    return p;
}

json::Value MakeTool(const char *name, const char *desc, json::Value props,
                     const std::vector<const char *> &required)
{
    json::Value schema = json::Value::Object();
    schema.Set("type", json::Value::String("object"));
    schema.Set("properties", std::move(props));
    if (!required.empty())
    {
        json::Value req = json::Value::Array();
        for (const char *r : required)
            req.Push(json::Value::String(r));
        schema.Set("required", std::move(req));
    }
    json::Value t = json::Value::Object();
    t.Set("name", json::Value::String(name));
    t.Set("description", json::Value::String(desc));
    t.Set("inputSchema", std::move(schema));
    t.Set("title", json::Value::String(ToolTitle(name)));
    t.Set("annotations", ToolAnnotations(name));
    json::Value os = ToolOutputSchema(name);
    if (!os.IsNull())
        t.Set("outputSchema", std::move(os));
    json::Value exec = json::Value::Object();
    exec.Set("taskSupport", json::Value::String(ToolTaskSupport(name)));
    t.Set("execution", std::move(exec));
    return t;
}

json::Value ErrJson(const std::string &msg)
{
    json::Value out = json::Value::Object();
    out.Set("ok", json::Value::Bool(false));
    out.Set("error", json::Value::String(msg));
    return out;
}

uint32_t ParseWin32MaskArg(const json::Value *v)
{
    if (!v || !v->IsArray())
        return 0;
    uint32_t mask = 0;
    for (const auto &it : v->items)
    {
        if (!it.IsString()) continue;
        std::string low = enc::ToLowerAscii(it.AsString());
        if (low == "all") mask |= 0x3Fu;
        else if (low == "file") mask |= 1u;
        else if (low == "window") mask |= 2u;
        else if (low == "registry") mask |= 4u;
        else if (low == "dll") mask |= 8u;
        else if (low == "process") mask |= 16u;
        else if (low == "com") mask |= 32u;
    }
    return mask;
}

bool ReadFileUtf8ForInline(const std::string &file_path, std::string &out_src)
{
    if (file_path.empty())
        return false;
    std::wstring wp = enc::Utf8ToWide(file_path);
    HANDLE h = CreateFileW(wp.c_str(), GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE,
                           nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (h == INVALID_HANDLE_VALUE)
        return false;
    LARGE_INTEGER sz{};
    if (!GetFileSizeEx(h, &sz) || sz.QuadPart < 0 || sz.QuadPart > 8 * 1024 * 1024)
    {
        CloseHandle(h);
        return false;
    }
    out_src.resize((size_t)sz.QuadPart);
    DWORD rd = 0;
    bool ok = ReadFile(h, &out_src[0], (DWORD)out_src.size(), &rd, nullptr) != FALSE;
    CloseHandle(h);
    if (ok)
        out_src.resize((size_t)rd);
    return ok;
}

json::Value FrameToJson(const DbgpStackFrame &f)
{
    json::Value o = json::Value::Object();
    o.Set("level", json::Value::Int(f.level));
    o.Set("type", json::Value::String(f.type));
    o.Set("file", json::Value::String(f.filename));
    o.Set("line", json::Value::Int(f.lineno));
    o.Set("where", json::Value::String(f.where));
    return o;
}

json::Value PropertyToJson(const DbgpProperty &p)
{
    json::Value o = json::Value::Object();
    o.Set("name", json::Value::String(p.name));
    if (!p.fullname.empty()) o.Set("fullname", json::Value::String(p.fullname));
    o.Set("type", json::Value::String(p.type));
    if (!p.facet.empty()) o.Set("facet", json::Value::String(p.facet));
    if (!p.classname.empty()) o.Set("classname", json::Value::String(p.classname));
    if (!p.address.empty()) o.Set("address", json::Value::String(p.address));
    o.Set("value", json::Value::String(p.value));
    if (p.has_children || !p.children.empty())
    {
        o.Set("hasChildren", json::Value::Bool(true));
        o.Set("numChildren", json::Value::Int(p.num_children));
        json::Value ch = json::Value::Array();
        for (const auto &c : p.children)
            ch.Push(PropertyToJson(c));
        o.Set("children", std::move(ch));
    }
    return o;
}

json::Value FormatCheckJson(const OneShotResult &r, const std::string &interp_name)
{
    json::Value out = json::Value::Object();
    out.Set("ok", json::Value::Bool(r.ok));
    if (!interp_name.empty())
        out.Set("interpreter", json::Value::String(interp_name));
    if (!r.ok)
    {
        if (r.died)
        {
            out.Set("died", json::Value::Bool(true));
            out.Set("code", json::Value::String(r.fault_code));
            if (!r.before_fault.empty())
                out.Set("before", json::Value::String(r.before_fault));
            if (!r.crash_report.IsNull())
                out.Set("crashReport", r.crash_report);
        }
        out.Set("error", json::Value::String(r.error_message));
        if (r.error_line > 0)
            out.Set("line", json::Value::Int(r.error_line));
        if (r.error_column > 0)
            out.Set("column", json::Value::Int(r.error_column));
    }
    if (!r.warnings.empty())
    {
        json::Value w = json::Value::Array();
        for (const auto &s : r.warnings)
            w.Push(json::Value::String(s));
        out.Set("warnings", std::move(w));
    }
    return out;
}

json::Value FormatUpstreamCallResult(const std::string &up, const std::string &tool, const json::Value &res)
{
    bool is_error = res.find("isError") && res.find("isError")->AsBool(false);
    std::string text;
    if (const json::Value *cv = res.find("content"))
    {
        if (cv->IsArray())
        {
            for (const auto &item : cv->items)
            {
                const json::Value *ty = item.find("type");
                const json::Value *tx = item.find("text");
                if (ty && ty->AsString() == "text" && tx)
                {
                    if (!text.empty()) text += "\n";
                    text += tx->AsString();
                }
            }
        }
    }
    json::Value out = json::Value::Object();
    out.Set("ok", json::Value::Bool(!is_error));
    out.Set("upstream", json::Value::String(up));
    out.Set("tool", json::Value::String(tool));
    out.Set("isError", json::Value::Bool(is_error));
    if (!text.empty())
    {
        out.Set("text", json::Value::String(text));
        json::Value parsed;
        if (json::Parse(text, parsed) && (parsed.IsObject() || parsed.IsArray()))
            out.Set("json", std::move(parsed));
    }
    if (const json::Value *sc = res.find("structuredContent"))
        out.Set("structuredContent", *sc);
    out.Set("result", res);
    return out;
}

} // namespace detail

ToolRegistry::ToolRegistry(OracleRouter &router, SessionManager &sessions,
                           GhydraClient *ghydra, RustAhkClient *rust_ahk, UpstreamManager *upstreams)
    : router_(router), sessions_(sessions), ghydra_(ghydra), rust_ahk_(rust_ahk), upstreams_(upstreams)
{
    // Scope-aware library symbols via the sibling Rust ahk `symbols` tool when
    // configured; otherwise the catalog falls back to its heuristic parse.
    libs_.SetSymbolProvider([this](const std::string &source) -> json::Value {
        if (rust_ahk_ && rust_ahk_->IsConfigured())
            return rust_ahk_->Symbols(source, "");
        return json::Value::Null();
    });
}

bool ToolRegistry::IsCompactCoreTool(const std::string &name)
{
    return name == "version" ||
           name == "check" ||
           name == "run" ||
           name == "oracle_config" ||
           name == "key_history" ||
           name == "tool_search" ||
           name == "tool_call" ||
           name == "artifact_query" ||
           name == "pipeline_run";
}

json::Value ToolRegistry::ToolsList() const
{
    json::Value all = AllToolsList();
    std::set<std::string> disabled;
    {
        std::lock_guard<std::mutex> lk(settings_mu_);
        disabled = disabled_;
    }
    json::Value filtered = json::Value::Array();
    if (const json::Value *arr = all.find("tools"))
    {
        for (const auto &t : arr->items)
        {
            const json::Value *nv = t.find("name");
            if (!nv) continue;
            std::string nm = nv->AsString();
            if (disabled.count(nm)) continue;
            if (tool_profile_ == ToolProfile::Compact && !IsCompactCoreTool(nm)) continue;
            filtered.Push(t);
        }
    }
    json::Value out = json::Value::Object();
    out.Set("tools", std::move(filtered));
    return out;
}

json::Value ToolRegistry::DispatchAnyTool(const std::string &name, const json::Value &args, DWORD timeout_ms)
{
    if (name.empty())
        return detail::ErrJson("tool name cannot be empty");

    if (upstreams_ && upstreams_->IsUpstreamTool(name))
    {
        json::Value fwd = args.IsObject() ? args : json::Value::Object();
        for (auto it = fwd.members.begin(); it != fwd.members.end(); ++it)
        {
            if (it->first == "inline")
            {
                fwd.members.erase(it);
                break;
            }
        }
        json::Value raw = upstreams_->CallExposed(name, fwd, timeout_ms);
        size_t sep = name.find("__");
        std::string pfx = (sep != std::string::npos) ? name.substr(0, sep) : std::string();
        std::string orig = (sep != std::string::npos) ? name.substr(sep + 2) : name;
        return detail::FormatUpstreamCallResult(pfx, orig, raw);
    }

    if (timeout_ms > 0 && name == "run" && (!args.IsObject() || !args.find("timeout_ms")))
    {
        json::Value adj = args.IsObject() ? args : json::Value::Object();
        adj.Set("timeout_ms", json::Value::Int((int64_t)timeout_ms));
        return CallTool(name, adj);
    }

    return CallTool(name, args);
}

json::Value ToolRegistry::CallTool(const std::string &name, const json::Value &args)
{
    std::string resolved = name;
    {
        std::lock_guard<std::mutex> lk(settings_mu_);
        auto a = aliases_.find(name);
        if (a != aliases_.end()) resolved = a->second;
        if (disabled_.count(resolved))
            return detail::ErrJson("tool is disabled: " + resolved);
    }
    ULONGLONG t0 = GetTickCount64();
    json::Value res = DispatchBuiltin(resolved, args);
    RecordCall(resolved, res, (uint64_t)(GetTickCount64() - t0));
    return res;
}

json::Value ToolRegistry::DispatchBuiltin(const std::string &name, const json::Value &args)
{
    if (name == "version") return ToolVersion(args);
    if (name == "oracle_config") return ToolOracleConfig(args);
    if (name == "upstream_config") return ToolUpstreamConfig(args);
    if (name == "upstream_call") return ToolUpstreamCall(args);
    if (name == "check") return ToolCheck(args);
    if (name == "run") return ToolRun(args);

    if (name == "debug_launch") return ToolDebugLaunch(args);
    if (name == "debug_terminate") return ToolDebugTerminate(args);
    if (name == "debug_sessions") return ToolDebugSessions(args);
    if (name == "debug_continue") return ToolDebugContinue(args);
    if (name == "debug_pause") return ToolDebugPause(args);
    if (name == "debug_step") return ToolDebugStep(args);
    if (name == "breakpoint_set") return ToolBreakpointSet(args);
    if (name == "breakpoint_list") return ToolBreakpointList(args);
    if (name == "breakpoint_remove") return ToolBreakpointRemove(args);
    if (name == "breakpoint_update") return ToolBreakpointUpdate(args);
    if (name == "stack_get") return ToolStackGet(args);
    if (name == "vars_get") return ToolVarsGet(args);
    if (name == "var_set") return ToolVarSet(args);
    if (name == "trace_control") return ToolTraceControl(args);
    if (name == "trace_read") return ToolTraceRead(args);
    if (name == "profile_get") return ToolProfileGet(args);
    if (name == "debug_attach") return ToolDebugAttach(args);
    if (name == "debug_detach") return ToolDebugDetach(args);
    if (name == "debug_processes") return ToolDebugProcesses(args);
    if (name == "timeline_read") return ToolTimelineRead(args);
    if (name == "trace_export") return ToolTraceExport(args);
    if (name == "debug_ui") return ToolDebugUi(args);
    if (name == "symbols_list") return ToolSymbolsList(args);
    if (name == "runtime_inspect") return ToolRuntimeInspect(args);
    if (name == "gui_render") return ToolGuiRender(args);
    if (name == "key_history") return ToolKeyHistory(args);
    if (name == "eval") return ToolEval(args);
    if (name == "autoitx") return ToolAutoItX(args);
    if (name == "call") return ToolCall(args);
    if (name == "watchpoint_set") return ToolWatchpointSet(args);
    if (name == "watchpoint_remove") return ToolWatchpointRemove(args);
    if (name == "diff_trace") return ToolDiffTrace(args);
    if (name == "memory_read") return ToolMemoryRead(args);
    if (name == "modules_list") return ToolModulesList(args);
    if (name == "rust_ahk_surface") return ToolRustAhkSurface(args);
    if (name == "probe_matrix") return ToolProbeMatrix(args);
    if (name == "uia_windows") return ToolUiaWindows(args);
    if (name == "uia_tree") return ToolUiaTree(args);
    if (name == "uia_find") return ToolUiaFind(args);
    if (name == "uia_element") return ToolUiaElement(args);
    if (name == "uia_under_cursor") return ToolUiaUnderCursor(args);
    if (name == "uia_highlight") return ToolUiaHighlight(args);
    if (name == "navigate") return ToolNavigate(args);
    if (name == "doc_search") return ToolDocSearch(args);
    if (name == "library_list") return ToolLibraryList(args);
    if (name == "library_info") return ToolLibraryInfo(args);
    if (name == "library_search") return ToolLibrarySearch(args);
    if (name == "library_import") return ToolLibraryImport(args);
    if (name == "tool_settings") return ToolToolSettings(args);
    if (name == "analytics") return ToolAnalytics(args);
    if (name == "file_view") return ToolFileView(args);
    if (name == "file_list") return ToolFileList(args);
    if (name == "file_create") return ToolFileCreate(args);
    if (name == "file_edit") return ToolFileEdit(args);
    if (name == "active_file") return ToolActiveFile(args);
    if (name == "vscode_open") return ToolVscodeOpen(args);
    if (name == "vscode_problems") return ToolVscodeProblems(args);
    if (name == "watch_validate") return ToolWatchValidate(args);
    if (name == "ghydra_status") return ToolGhydraStatus(args);
    if (name == "ghydra_decompile") return ToolGhydraDecompile(args);
    if (name == "ghydra_xrefs") return ToolGhydraXrefs(args);
    if (name == "ghydra_sync_crash") return ToolGhydraSyncCrash(args);
    if (name == "ghydra_discover_profile") return ToolGhydraDiscoverProfile(args);
    if (name == "tool_search") return ToolToolSearch(args);
    if (name == "tool_call") return ToolToolCall(args);
    if (name == "artifact_query") return ToolArtifactQuery(args);
    if (name == "pipeline_run") return ToolPipelineRun(args);

    json::Value out = json::Value::Object();
    out.Set("isError", json::Value::Bool(true));
    out.Set("error", json::Value::String("unknown tool: " + name));
    return out;
}

} // namespace hub
