// MCP tool schemas and dispatchers for ahk-mcp.exe.

#include "tools.h"
#include "../common/encoding.h"

namespace hub {

namespace {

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

} // namespace

ToolRegistry::ToolRegistry(OracleRouter &router, SessionManager &sessions,
                           GhydraClient *ghydra, RustAhkClient *rust_ahk, UpstreamManager *upstreams)
    : router_(router), sessions_(sessions), ghydra_(ghydra), rust_ahk_(rust_ahk), upstreams_(upstreams)
{
}

bool ToolRegistry::IsCompactCoreTool(const std::string &name)
{
    return name == "version" ||
           name == "check" ||
           name == "run" ||
           name == "oracle_config" ||
           name == "tool_search" ||
           name == "tool_call" ||
           name == "artifact_query" ||
           name == "pipeline_run";
}

json::Value ToolRegistry::ToolsList() const
{
    json::Value all = AllToolsList();
    if (tool_profile_ == ToolProfile::Full)
        return all;

    json::Value filtered = json::Value::Array();
    if (const json::Value *arr = all.find("tools"))
    {
        for (const auto &t : arr->items)
        {
            const json::Value *nv = t.find("name");
            if (nv && IsCompactCoreTool(nv->AsString()))
                filtered.Push(t);
        }
    }
    json::Value out = json::Value::Object();
    out.Set("tools", std::move(filtered));
    return out;
}

json::Value ToolRegistry::AllToolsList() const
{
    json::Value list = json::Value::Array();

    {
        json::Value props = json::Value::Object();
        props.Set("interpreter", Prop("string", "Oracle name (v1, v2, v2.1, h-v1, h-v2, auto) or path to AutoHotkey*.exe"));
        list.Push(MakeTool("version", "Return version, architecture, SHA-256, and capabilities of available oracles.", std::move(props), {}));
    }
    {
        json::Value props = json::Value::Object();
        props.Set("action", Prop("string", "Operation: get (default) | set | clear | reload | save"));
        props.Set("oracle", Prop("string", "Target oracle name (v1, v1-x86, v2, v2-x86, v2.1, v2.1-x86, h-v1, h-v1-x86, h-v2, h-v2-x86, or custom name)"));
        props.Set("path", Prop("string", "Explicit executable path (AutoHotkey*.exe) for the specified oracle"));
        props.Set("sha256", Prop("string", "Override expected SHA-256 checksum (64 hex chars) for the specified oracle, or empty/null to clear"));
        props.Set("version", Prop("string", "Optional version label associated with a custom hash override"));
        props.Set("upstream_url", Prop("string", "Optional upstream URL or note associated with a custom hash override"));
        props.Set("adopt_current_hash", Prop("boolean", "Adopt the active binary's actual SHA-256 as the expected hash (for 'oracle', or all oracles if omitted)"));
        props.Set("oracles", Prop("object", "Bulk map of oracle -> path string OR {path?, sha256?, version?, upstreamUrl?, adopt_current_hash?}"));
        props.Set("hashes", Prop("object", "Bulk map of oracle -> sha256 string OR {sha256, version?, upstreamUrl?}"));
        props.Set("clear_path", Prop("boolean", "When action is clear, remove pinned executable path override(s) and re-run auto-discovery"));
        props.Set("clear_hash", Prop("boolean", "When action is clear, remove expected SHA-256 override(s) and revert to profiles/*.json"));
        props.Set("reload_profiles", Prop("boolean", "ReloadTier-1 JSON profiles from --profiles-dir and re-evaluate checksums"));
        props.Set("config_path", Prop("string", "Optional JSON config file path to reload from or save to (defaults to active config / oracles.json)"));
        props.Set("save", Prop("boolean", "Persist pinned oracle paths and SHA-256 hash overrides to config_path"));
        props.Set("rust_ahk", Prop("string", "Optional path to sibling Rust ahk.exe (or empty string to clear)"));
        list.Push(MakeTool("oracle_config", "Inspect, set, swap, persist, or clear per-version AutoHotkey executable paths and expected SHA-256 checksums live.", std::move(props), {}));
    }
    {
        json::Value props = json::Value::Object();
        props.Set("action", Prop("string", "Operation: list (default) | add | remove | restart | refresh | save"));
        props.Set("name", Prop("string", "Upstream name (1-32 chars [A-Za-z0-9_-]); its tools are exposed as <prefix>__<tool>"));
        props.Set("spec", Prop("object", "Full mcpServers-style spec: {command, args, cwd, env} | {commandLine} | {url, headers} | {tcp: 'host:port', token}, plus optional prefix, exposure (direct|deferred), include, exclude, timeoutMs, startupTimeoutMs, disabled"));
        props.Set("exposure", Prop("string", "Exposure mode in tools/list: direct | deferred (defaults to direct in full profile, deferred in compact profile)"));
        props.Set("command", Prop("string", "stdio: executable or script (resolved on PATH; .cmd/.bat wrapped with cmd.exe)"));
        json::Value a = Prop("array", "stdio: command arguments");
        a.Set("items", Prop("string", "Argument"));
        props.Set("args", std::move(a));
        props.Set("commandLine", Prop("string", "stdio: full raw command line (alternative to command + args)"));
        props.Set("cwd", Prop("string", "stdio: working directory"));
        props.Set("env", Prop("object", "stdio: extra environment variables"));
        props.Set("url", Prop("string", "Streamable HTTP endpoint (http:// or https://)"));
        props.Set("headers", Prop("object", "HTTP headers (e.g. Authorization)"));
        props.Set("tcp", Prop("string", "Newline-delimited JSON-RPC over TCP: host:port"));
        props.Set("token", Prop("string", "Optional TCP token handshake ({\"token\":...} -> {\"ok\":true}), e.g. Rust ahk --serve"));
        props.Set("prefix", Prop("string", "Tool name prefix (defaults to name)"));
        json::Value inc = Prop("array", "Only expose these upstream tool names");
        inc.Set("items", Prop("string", "Tool name"));
        props.Set("include", std::move(inc));
        json::Value exc = Prop("array", "Hide these upstream tool names");
        exc.Set("items", Prop("string", "Tool name"));
        props.Set("exclude", std::move(exc));
        props.Set("timeout_ms", Prop("integer", "Per-call timeout (default 120000)"));
        props.Set("startup_timeout_ms", Prop("integer", "initialize + tools/list timeout (default 20000)"));
        props.Set("include_tools", Prop("boolean", "Include each upstream's exposed tool list in the response"));
        props.Set("save", Prop("boolean", "Persist the upstream set into the active config JSON (oracles.json) under 'upstreams'"));
        props.Set("config_path", Prop("string", "Optional config file path for save"));
        list.Push(MakeTool("upstream_config", "List, add, remove, restart, refresh, or persist third-party MCP servers aggregated by the hub (stdio, Streamable HTTP, or TCP).", std::move(props), {}));
    }
    {
        json::Value props = json::Value::Object();
        props.Set("upstream", Prop("string", "Upstream name"));
        props.Set("tool", Prop("string", "Original tool name on the upstream server"));
        props.Set("arguments", Prop("object", "Tool arguments"));
        props.Set("timeout_ms", Prop("integer", "Optional per-call timeout override"));
        list.Push(MakeTool("upstream_call", "Call any tool on an aggregated upstream MCP server by its original name (works even if the host cached tools/list).", std::move(props), {"upstream", "tool"}));
    }
    {
        json::Value props = json::Value::Object();
        props.Set("source", Prop("string", "AutoHotkey source code to validate"));
        props.Set("file", Prop("string", "Optional file path instead of inline source"));
        props.Set("interpreter", Prop("string", "Oracle name (v1, v2, v2.1, h-v1, h-v2, auto) or path to AutoHotkey*.exe"));
        list.Push(MakeTool("check", "Parse and validate an AutoHotkey script without running it, returning line, column, error, and warnings.", std::move(props), {}));
    }
    {
        json::Value props = json::Value::Object();
        props.Set("source", Prop("string", "AutoHotkey source code to run"));
        props.Set("file", Prop("string", "Optional file path instead of inline source"));
        props.Set("interpreter", Prop("string", "Oracle name (v1, v2, v2.1, h-v1, h-v2, auto) or path to AutoHotkey*.exe"));
        json::Value args_prop = Prop("array", "Arguments passed to A_Args in order");
        args_prop.Set("items", Prop("string", "Argument string"));
        props.Set("args", std::move(args_prop));
        props.Set("stdin", Prop("string", "Optional standard input string"));
        props.Set("cwd", Prop("string", "Optional working directory"));
        props.Set("env", Prop("object", "Optional environment variable overrides"));
        props.Set("timeout_ms", Prop("integer", "Timeout in milliseconds (default 60000)"));
        props.Set("trace", Prop("boolean", "Enable in-memory execution tracing and profiling"));
        json::Value wc = Prop("array", "Opt-in Win32/COM/DllCall categories to capture with trace: file | window | registry | dll | process | com | all | none");
        wc.Set("items", Prop("string", "Category name"));
        props.Set("win32_categories", std::move(wc));
        props.Set("render_gui", Prop("boolean", "Render script GUI windows on the target desktop instead of keeping them in memory (default false)"));
        list.Push(MakeTool("run", "Execute an AutoHotkey script in an isolated desktop with synchronous dialog capture.", std::move(props), {}));
    }
    {
        json::Value props = json::Value::Object();
        props.Set("source", Prop("string", "Inline AutoHotkey source code"));
        props.Set("file", Prop("string", "Path to existing .ahk file"));
        props.Set("interpreter", Prop("string", "Oracle name (v1, v2, v2.1, h-v1, h-v2, auto) or path to AutoHotkey*.exe"));
        json::Value args_prop = Prop("array", "Arguments passed to A_Args");
        args_prop.Set("items", Prop("string", "Argument string"));
        props.Set("args", std::move(args_prop));
        props.Set("cwd", Prop("string", "Optional working directory"));
        props.Set("env", Prop("object", "Optional environment variable overrides"));
        props.Set("stop_on_entry", Prop("boolean", "Pause before executing line 1 (default true)"));
        props.Set("headless", Prop("boolean", "Run on isolated desktop (default true)"));
        props.Set("suppress_dialogs", Prop("boolean", "Capture and suppress MsgBox, FileSelect, and error dialogs in memory (default true)"));
        props.Set("render_gui", Prop("boolean", "Render script GUIs on screen immediately; when false (default), GUIs stay in memory until gui_render(action='show')"));
        props.Set("trace", Prop("boolean", "Enable in-memory trace ring buffer"));
        list.Push(MakeTool("debug_launch", "Launch an AutoHotkey script under an unmodified oracle in live debug mode.", std::move(props), {}));
    }
    {
        json::Value props = json::Value::Object();
        props.Set("session_id", Prop("string", "Debug session ID"));
        list.Push(MakeTool("debug_terminate", "Terminate a debug session and return collected output/dialogs.", std::move(props), {"session_id"}));
    }
    {
        json::Value props = json::Value::Object();
        list.Push(MakeTool("debug_sessions", "List active and completed debug sessions.", std::move(props), {}));
    }
    {
        json::Value props = json::Value::Object();
        props.Set("session_id", Prop("string", "Debug session ID"));
        props.Set("wait_ms", Prop("integer", "Milliseconds to wait for a breakpoint/exit before returning running (default 5000)"));
        list.Push(MakeTool("debug_continue", "Resume execution until breakpoint, exception, or exit.", std::move(props), {"session_id"}));
    }
    {
        json::Value props = json::Value::Object();
        props.Set("session_id", Prop("string", "Debug session ID"));
        list.Push(MakeTool("debug_pause", "Pause a running or idle-loop debug session.", std::move(props), {"session_id"}));
    }
    {
        json::Value props = json::Value::Object();
        props.Set("session_id", Prop("string", "Debug session ID"));
        props.Set("mode", Prop("string", "Step mode: into, over, or out (default over)"));
        props.Set("wait_ms", Prop("integer", "Wait timeout in milliseconds (default 10000)"));
        list.Push(MakeTool("debug_step", "Single-step execution (into, over, or out).", std::move(props), {"session_id"}));
    }
    {
        json::Value props = json::Value::Object();
        props.Set("session_id", Prop("string", "Debug session ID"));
        props.Set("type", Prop("string", "Breakpoint type: line (default) or exception"));
        props.Set("file", Prop("string", "Source file path (defaults to main script)"));
        props.Set("line", Prop("integer", "1-based line number for line breakpoints"));
        props.Set("enabled", Prop("boolean", "Initial enabled state (default true)"));
        props.Set("temporary", Prop("boolean", "Auto-remove after first hit (default false)"));
        props.Set("condition", Prop("string", "Optional fast condition expression (e.g. 'i == 42')"));
        props.Set("hit_condition", Prop("string", "Optional hit-count operator: '==', '>=', or '%'"));
        props.Set("hit_value", Prop("integer", "Target hit count for hit_condition"));
        props.Set("log_message", Prop("string", "Logpoint template (logs to trace buffer without pausing; supports {var})"));
        list.Push(MakeTool("breakpoint_set", "Set a line, exception, conditional, hit-count, or logpoint breakpoint.", std::move(props), {"session_id"}));
    }
    {
        json::Value props = json::Value::Object();
        props.Set("session_id", Prop("string", "Debug session ID"));
        list.Push(MakeTool("breakpoint_list", "List active breakpoints in a debug session.", std::move(props), {"session_id"}));
    }
    {
        json::Value props = json::Value::Object();
        props.Set("session_id", Prop("string", "Debug session ID"));
        props.Set("id", Prop("integer", "Breakpoint ID"));
        list.Push(MakeTool("breakpoint_remove", "Remove a breakpoint by ID.", std::move(props), {"session_id", "id"}));
    }
    {
        json::Value props = json::Value::Object();
        props.Set("session_id", Prop("string", "Debug session ID"));
        props.Set("id", Prop("integer", "Breakpoint ID"));
        props.Set("state", Prop("string", "New state: enabled or disabled"));
        props.Set("line", Prop("integer", "Optional new line number"));
        list.Push(MakeTool("breakpoint_update", "Enable, disable, or move a breakpoint.", std::move(props), {"session_id", "id"}));
    }
    {
        json::Value props = json::Value::Object();
        props.Set("session_id", Prop("string", "Debug session ID"));
        list.Push(MakeTool("stack_get", "Return the full AHK call stack for a paused session.", std::move(props), {"session_id"}));
    }
    {
        json::Value props = json::Value::Object();
        props.Set("session_id", Prop("string", "Debug session ID"));
        props.Set("context", Prop("string", "Scope: local (default), global, or all"));
        props.Set("depth", Prop("integer", "Stack frame depth (default 0)"));
        props.Set("name", Prop("string", "Optional variable or property path (e.g. obj.key) to inspect specifically"));
        list.Push(MakeTool("vars_get", "Inspect local/global variables and nested objects at a stack frame.", std::move(props), {"session_id"}));
    }
    {
        json::Value props = json::Value::Object();
        props.Set("session_id", Prop("string", "Debug session ID"));
        props.Set("name", Prop("string", "Variable or property path"));
        props.Set("value", Prop("string", "New value as string"));
        props.Set("type", Prop("string", "Value type: string (default), integer, or float"));
        props.Set("context", Prop("string", "Scope: local (default) or global"));
        props.Set("depth", Prop("integer", "Stack frame depth (default 0)"));
        list.Push(MakeTool("var_set", "Mutate a variable or object property live in a paused debug session.", std::move(props), {"session_id", "name", "value"}));
    }
    {
        json::Value props = json::Value::Object();
        props.Set("session_id", Prop("string", "Debug session ID"));
        props.Set("enabled", Prop("boolean", "Enable or disable tracing (default true)"));
        props.Set("clear", Prop("boolean", "Clear existing ring buffer and profiler counters (default false)"));
        props.Set("capacity", Prop("integer", "Optional new ring buffer capacity (power of 2, up to 4194304)"));
        props.Set("trace_calls", Prop("boolean", "Record function CallEnter/CallLeave transition events in ring trace"));
        json::Value wc = Prop("array", "Opt-in Win32/COM/DllCall boundary trace categories: file | window | registry | dll | process | com | all | none");
        wc.Set("items", Prop("string", "Category name"));
        props.Set("win32_categories", std::move(wc));
        list.Push(MakeTool("trace_control", "Start, stop, clear, resize, or toggle Win32/call boundary tracing on the in-memory flight recorder.", std::move(props), {"session_id"}));
    }
    {
        json::Value props = json::Value::Object();
        props.Set("session_id", Prop("string", "Debug session ID"));
        props.Set("since_seq", Prop("integer", "Only return events with seq >= since_seq"));
        props.Set("max_events", Prop("integer", "Maximum events to return from tail (default 200)"));
        props.Set("file_filter", Prop("string", "Optional substring filter on source filename"));
        props.Set("kind_filter", Prop("integer", "Optional EventKind filter (1=line, 2=logpoint, 3=breakpoint, 4=throw, 5=watchpoint, 6=win32, 7=call_enter, 8=call_leave)"));
        list.Push(MakeTool("trace_read", "Query events from the in-memory execution ring buffer.", std::move(props), {"session_id"}));
    }
    {
        json::Value props = json::Value::Object();
        props.Set("session_id", Prop("string", "Debug session ID"));
        list.Push(MakeTool("profile_get", "Return per-line hit counts, exclusive microsecond hotspots, and line coverage.", std::move(props), {"session_id"}));
    }
    {
        json::Value props = json::Value::Object();
        props.Set("pid", Prop("integer", "Process ID of an already-running AutoHotkey process"));
        props.Set("pause_on_attach", Prop("boolean", "Pause execution upon DBGp attach (default true)"));
        props.Set("trace", Prop("boolean", "Enable execution tracer on attach (default false)"));
        props.Set("trace_capacity", Prop("integer", "Optional ring buffer size (power of 2)"));
        props.Set("suppress_dialogs", Prop("boolean", "Enable IAT dialog shield on attached target (default true)"));
        props.Set("render_gui", Prop("boolean", "Keep existing GUI windows rendered on attach (default true; false suppresses subsequent shows)"));
        list.Push(MakeTool("debug_attach", "Attach non-invasively to a running AutoHotkey process and open an interactive debug session.", std::move(props), {"pid"}));
    }
    {
        json::Value props = json::Value::Object();
        props.Set("session_id", Prop("string", "Debug session ID"));
        list.Push(MakeTool("debug_detach", "Detach debugger and payload hooks cleanly while leaving the target process running.", std::move(props), {"session_id"}));
    }
    {
        json::Value props = json::Value::Object();
        props.Set("session_id", Prop("string", "Debug session ID"));
        props.Set("filter", Prop("string", "Optional case-insensitive substring filter for symbol names"));
        list.Push(MakeTool("symbols_list", "List loaded source files, global variables, discovered functions, and executed lines.", std::move(props), {"session_id"}));
    }
    {
        json::Value props = json::Value::Object();
        props.Set("session_id", Prop("string", "Debug session ID"));
        props.Set("aspect", Prop("string", "Aspect to inspect: all | threads | hotkeys | timers | messages | guis | key_history | list_lines | dialogs"));
        list.Push(MakeTool("runtime_inspect", "Inspect live AutoHotkey runtime state (OS/AHK threads, GUIs, timers, list-lines, messages, dialogs).", std::move(props), {"session_id"}));
    }
    {
        json::Value props = json::Value::Object();
        props.Set("session_id", Prop("string", "Debug session ID"));
        props.Set("action", Prop("string", "Action: list (default) | inspect (with child controls) | show | hide | configure"));
        props.Set("hwnd", Prop("string", "Optional target window handle (hex string e.g. '0x1234' or integer); omitted targets all tracked script GUIs"));
        props.Set("render_gui", Prop("boolean", "For action='configure': enable or disable automatic GUI rendering"));
        props.Set("suppress_dialogs", Prop("boolean", "For action='configure': enable or disable dialog/popup capture"));
        list.Push(MakeTool("gui_render", "Inspect in-memory script GUIs/controls without showing windows, or render/hide a GUI on demand during debugging.", std::move(props), {"session_id"}));
    }
    {
        json::Value props = json::Value::Object();
        props.Set("session_id", Prop("string", "Debug session ID"));
        props.Set("expr", Prop("string", "Variable name, dotted/indexed property, or expression to evaluate"));
        props.Set("context", Prop("string", "Scope when using DBGp property lookup: local (default) | global"));
        props.Set("depth", Prop("integer", "Stack frame depth (default 0)"));
        list.Push(MakeTool("eval", "Evaluate a variable, object path, or expression safely inside the debugged target.", std::move(props), {"session_id", "expr"}));
    }
    {
        json::Value props = json::Value::Object();
        props.Set("session_id", Prop("string", "Debug session ID"));
        props.Set("func", Prop("string", "Name of a script function or built-in function to invoke"));
        json::Value args_prop = Prop("array", "Positional arguments to pass to the function");
        args_prop.Set("items", json::Value::Object());
        props.Set("args", std::move(args_prop));
        list.Push(MakeTool("call", "Invoke an AutoHotkey function on the target main thread safely and return its value.", std::move(props), {"session_id", "func"}));
    }
    {
        json::Value props = json::Value::Object();
        props.Set("session_id", Prop("string", "Debug session ID"));
        props.Set("var", Prop("string", "Global/module variable name to watch using hardware debug register DR0..DR3"));
        props.Set("address", Prop("string", "Optional raw hex/integer memory address to watch instead of variable name"));
        props.Set("size", Prop("integer", "Watch width in bytes: 1, 2, 4, or 8 (x64)"));
        props.Set("mode", Prop("string", "Trigger mode: write (default) | readwrite | exec"));
        list.Push(MakeTool("watchpoint_set", "Set a zero-overhead CPU hardware watchpoint (DR0..DR3) logging memory writes in the ring trace.", std::move(props), {"session_id"}));
    }
    {
        json::Value props = json::Value::Object();
        props.Set("session_id", Prop("string", "Debug session ID"));
        props.Set("slot", Prop("integer", "Hardware watchpoint slot 0..3 returned by watchpoint_set"));
        list.Push(MakeTool("watchpoint_remove", "Clear a hardware debug register watchpoint slot.", std::move(props), {"session_id", "slot"}));
    }
    {
        json::Value props = json::Value::Object();
        props.Set("source", Prop("string", "AHK script source text"));
        props.Set("file", Prop("string", "Path to .ahk script file"));
        props.Set("interp_a", Prop("string", "First interpreter oracle (e.g. v2.1)"));
        props.Set("interp_b", Prop("string", "Second interpreter oracle (e.g. h-v2)"));
        json::Value args_prop = Prop("array", "Command-line arguments passed as A_Args");
        args_prop.Set("items", Prop("string", "Argument"));
        props.Set("args", std::move(args_prop));
        props.Set("timeout_ms", Prop("integer", "Per-run timeout in milliseconds (default 15000)"));
        props.Set("trace_capacity", Prop("integer", "Optional trace ring capacity (power of 2)"));
        list.Push(MakeTool("diff_trace", "Run a script under two interpreters with flight recording enabled and report the first execution divergence.", std::move(props), {"interp_a", "interp_b"}));
    }
    {
        json::Value props = json::Value::Object();
        props.Set("rescan", Prop("boolean", "Force re-probing --ghydra-url / GHYDRA_MCP_URL / 127.0.0.1:8192..8207 (default false)"));
        list.Push(MakeTool("ghydra_status", "Check optional GhydraMCP REST connection, active Ghidra program metadata, and imageBase.", std::move(props), {}));
    }
    {
        json::Value props = json::Value::Object();
        props.Set("target", Prop("string", "Runtime VA/RVA hex address (e.g. 0x7FF612340000) or function FQN/name"));
        props.Set("runtime_base", Prop("string", "Optional runtime module base VA for VA->RVA->Ghidra rebasing (hex string or integer)"));
        list.Push(MakeTool("ghydra_decompile", "Decompile a native AutoHotkey function by symbol name or rebased runtime address via GhydraMCP.", std::move(props), {"target"}));
    }
    {
        json::Value props = json::Value::Object();
        props.Set("target", Prop("string", "Address (hex, rebased if runtime_base provided) or string query to search in Ghidra"));
        props.Set("runtime_base", Prop("string", "Optional runtime module base VA for rebasing"));
        props.Set("direction", Prop("string", "XRef direction for addresses: to (default) | from"));
        list.Push(MakeTool("ghydra_xrefs", "Query cross-references to/from an address or search strings in GhydraMCP.", std::move(props), {"target"}));
    }
    {
        json::Value props = json::Value::Object();
        props.Set("crash_report", Prop("object", "Crash report object returned by run/check/debug_sessions"));
        props.Set("session_id", Prop("string", "Or specify a crashed debug session ID to pull its crashReport automatically"));
        list.Push(MakeTool("ghydra_sync_crash", "Rebase crash faultLocation and nativeBacktrace RVAs into Ghidra and annotate them with AHK line comments.", std::move(props), {}));
    }
    {
        json::Value props = json::Value::Object();
        props.Set("oracle", Prop("string", "Oracle name to label the synthesized Tier-1 profile"));
        list.Push(MakeTool("ghydra_discover_profile", "Query GhydraMCP functions/data endpoints to synthesize a Tier-1 JSON offset profile skeleton.", std::move(props), {}));
    }
    {
        json::Value props = json::Value::Object();
        props.Set("session_id", Prop("string", "Debug session ID"));
        props.Set("address", Prop("string", "Target virtual address (hex string e.g. 0x7FF600001000 or integer)"));
        props.Set("size", Prop("integer", "Byte count to read (1..65536, default 64)"));
        props.Set("format", Prop("string", "Optional decoded view: hex (default) | ascii | utf16 | u32 | u64"));
        list.Push(MakeTool("memory_read", "Safely inspect raw virtual memory bytes and region protection inside the target process.", std::move(props), {"session_id", "address"}));
    }
    {
        json::Value props = json::Value::Object();
        props.Set("session_id", Prop("string", "Debug session ID"));
        list.Push(MakeTool("modules_list", "List loaded DLL/EXE base addresses and discovered runtime symbol/RVA layout for Ghidra correlation.", std::move(props), {"session_id"}));
    }
    {
        json::Value props = json::Value::Object();
        props.Set("dialect", Prop("string", "Rust ahk dialect: v1 | v2 (default) | v2.1 | ks | ks20"));
        props.Set("name", Prop("string", "Optional symbol/built-in name (e.g. StrLen, Array.Push) to inspect state and behavior"));
        list.Push(MakeTool("rust_ahk_surface", "Query the sibling Rust ahk MCP `surface` tool for language surface coverage and probes.", std::move(props), {}));
    }
    {
        json::Value props = json::Value::Object();
        json::Value cases_prop = Prop("array", "List of probe cases ({name?, source, args?})");
        cases_prop.Set("items", json::Value::Object());
        props.Set("cases", std::move(cases_prop));
        json::Value interps_prop = Prop("array", "Interpreters to compare (e.g. v1, v2, v2.1, h-v2, rust-v2, rust-v2.1); defaults to primary oracles + rust-v2.1");
        interps_prop.Set("items", Prop("string", "Interpreter name"));
        props.Set("interpreters", std::move(interps_prop));
        props.Set("mode", Prop("string", "Probe mode: check (default) | run"));
        json::Value wc = Prop("array", "Optional Win32 categories when mode == run");
        wc.Set("items", Prop("string", "Category name"));
        props.Set("win32_categories", std::move(wc));
        props.Set("trace", Prop("boolean", "Enable execution tracing when mode == run"));
        props.Set("timeout_ms", Prop("integer", "Per-run timeout in milliseconds (default 15000)"));
        list.Push(MakeTool("probe_matrix", "Run a batch of scripts across multiple vanilla and Rust AHK interpreters and report parity or behavioral divergences.", std::move(props), {"cases"}));
    }
    {
        json::Value props = json::Value::Object();
        props.Set("query", Prop("string", "Natural language, keyword, or wildcard query (e.g. 'hardware watchpoint', 'decompile crash RVA', 'ghydra_*')"));
        props.Set("upstream", Prop("string", "Optional source filter: 'builtin' or upstream name/prefix"));
        props.Set("limit", Prop("integer", "Maximum matches to return (default 8, max 25)"));
        props.Set("include_schema", Prop("boolean", "Include full JSON inputSchema in each match (default false)"));
        list.Push(MakeTool("tool_search", "Search built-in and aggregated upstream tools via BM25 + optional semantic rerank.", std::move(props), {"query"}));
    }
    {
        json::Value props = json::Value::Object();
        props.Set("name", Prop("string", "Target tool name (built-in or <prefix>__<tool>)"));
        props.Set("arguments", Prop("object", "Arguments object passed to the target tool"));
        list.Push(MakeTool("tool_call", "Invoke any indexed built-in or upstream tool by name (essential in compact profile).", std::move(props), {"name"}));
    }
    {
        json::Value props = json::Value::Object();
        props.Set("id", Prop("string", "Artifact handle (e.g. 'art-0001') or 'list' to enumerate stored artifacts"));
        props.Set("action", Prop("string", "Optional action: query (default) | list | delete"));
        props.Set("list", Prop("boolean", "List all live artifacts in RAM/disk store"));
        props.Set("mode", Prop("string", "Inspection mode: stats (default) | slice | path | search"));
        props.Set("path", Prop("string", "JSON dot/bracket selector (e.g. 'crashReport.registers', 'events[0..5]')"));
        props.Set("offset", Prop("integer", "0-based start offset for mode='slice' (default 0)"));
        props.Set("limit", Prop("integer", "Maximum items/lines/matches to return"));
        props.Set("query", Prop("string", "Search query or regex pattern for mode='search'"));
        props.Set("regex", Prop("boolean", "Treat query as ECMAScript regex (default false)"));
        props.Set("context", Prop("integer", "Neighboring index window (0..5, default 1) for mode='search'"));
        props.Set("persist", Prop("boolean", "Persist artifact JSON to --artifacts-dir (or temp dir) for cross-agent handoff"));
        list.Push(MakeTool("artifact_query", "Inspect, slice, path-select, or BM25/regex-search spilled large tool artifacts.", std::move(props), {}));
    }
    {
        json::Value props = json::Value::Object();
        json::Value nodes_prop = Prop("array", "DAG nodes: [{id, tool, args?, depends_on?, when?, on_error?, timeout_ms?}]");
        nodes_prop.Set("items", json::Value::Object());
        props.Set("nodes", std::move(nodes_prop));
        props.Set("preset", Prop("string", "Named pipeline preset from config 'pipelines'"));
        props.Set("vars", Prop("object", "Input variables substituted via ${vars.<name>}"));
        json::Value rn_prop = Prop("array", "Node IDs to return (defaults to leaf nodes)");
        rn_prop.Set("items", Prop("string", "Node ID"));
        props.Set("return_nodes", std::move(rn_prop));
        props.Set("select", Prop("object", "Per-node projected field paths: {nodeId: ['ok', 'crashReport.faultLocation']}"));
        props.Set("max_concurrency", Prop("integer", "Worker threads 1..8 (default 4)"));
        props.Set("timeout_ms", Prop("integer", "Pipeline-wide timeout in milliseconds"));
        props.Set("save_artifacts", Prop("boolean", "Store full intermediate node outputs into ArtifactStore"));
        props.Set("list_presets", Prop("boolean", "List configured pipeline presets"));
        props.Set("action", Prop("string", "Optional action: run (default) | list"));
        list.Push(MakeTool("pipeline_run", "Execute a declarative DAG of built-in and upstream tools in parallel with typed ${steps.*} interpolation and field projection.", std::move(props), {}));
    }

    json::Value out = json::Value::Object();
    out.Set("tools", std::move(list));
    return out;
}

json::Value ToolRegistry::BuildOracleEntryJson(const Oracle &o) const
{
    json::Value d = json::Value::Object();
    d.Set("version", json::Value::String(o.pe.file_version));
    if (!o.profile_version.empty())
        d.Set("profileVersion", json::Value::String(o.profile_version));
    if (!o.profile_name.empty())
        d.Set("profile", json::Value::String(o.profile_name));
    d.Set("bits", json::Value::Int(o.pe.bits));
    d.Set("sha256", json::Value::String(o.pe.sha256));
    d.Set("checksumMatched", json::Value::Bool(o.checksum_matched));
    d.Set("isLatestChecksum", json::Value::Bool(o.is_latest_checksum));
    d.Set("hashOverridden", json::Value::Bool(o.hash_overridden));
    d.Set("pinned", json::Value::Bool(o.pinned));
    std::string expected = router_.ExpectedLatestSha256(o.name);
    if (!expected.empty())
        d.Set("expectedLatestSha256", json::Value::String(expected));
    d.Set("path", json::Value::String(enc::WideToUtf8(o.path)));
    return d;
}

json::Value ToolRegistry::BuildOraclesMapJson() const
{
    json::Value details = json::Value::Object();
    for (const auto &o : router_.All())
        details.Set(o.name, BuildOracleEntryJson(o));
    return details;
}

json::Value ToolRegistry::BuildLatestChecksumsJson() const
{
    json::Value latest_map = json::Value::Object();
    for (const auto &p : router_.Profiles())
    {
        if (!p.is_latest || p.oracle.empty())
            continue;
        json::Value le = json::Value::Object();
        le.Set("profile", json::Value::String(p.name));
        le.Set("version", json::Value::String(p.version));
        le.Set("bits", json::Value::Int(p.bits));
        le.Set("sha256", json::Value::String(p.sha256));
        if (!p.upstream_url.empty())
            le.Set("upstreamUrl", json::Value::String(p.upstream_url));
        latest_map.Set(p.oracle, std::move(le));
    }

    for (const auto &kv : router_.HashOverrides())
    {
        json::Value *existing = latest_map.find_mut(kv.first.c_str());
        if (existing && existing->IsObject())
        {
            if (const json::Value *psha = existing->find("sha256"))
                existing->Set("profileSha256", *psha);
            existing->Set("sha256", json::Value::String(kv.second.sha256));
            existing->Set("overridden", json::Value::Bool(true));
            if (!kv.second.version.empty())
                existing->Set("version", json::Value::String(kv.second.version));
            if (!kv.second.upstream_url.empty())
                existing->Set("upstreamUrl", json::Value::String(kv.second.upstream_url));
        }
        else
        {
            json::Value le = json::Value::Object();
            le.Set("profile", json::Value::String("custom:" + kv.first));
            if (!kv.second.version.empty())
                le.Set("version", json::Value::String(kv.second.version));
            le.Set("sha256", json::Value::String(kv.second.sha256));
            le.Set("overridden", json::Value::Bool(true));
            if (!kv.second.upstream_url.empty())
                le.Set("upstreamUrl", json::Value::String(kv.second.upstream_url));
            latest_map.Set(kv.first, std::move(le));
        }
    }
    return latest_map;
}

json::Value ToolRegistry::BuildHashOverridesJson() const
{
    json::Value out = json::Value::Object();
    for (const auto &kv : router_.HashOverrides())
    {
        json::Value entry = json::Value::Object();
        entry.Set("sha256", json::Value::String(kv.second.sha256));
        if (!kv.second.version.empty())
            entry.Set("version", json::Value::String(kv.second.version));
        if (!kv.second.upstream_url.empty())
            entry.Set("upstreamUrl", json::Value::String(kv.second.upstream_url));
        out.Set(kv.first, std::move(entry));
    }
    return out;
}

json::Value ToolRegistry::ToolVersion(const json::Value &args)
{
    const json::Value *iv = args.find("interpreter");
    std::string interp = (iv && iv->IsString() && !iv->AsString().empty()) ? iv->AsString() : "auto";

    if (interp == "auto" || interp == "all")
    {
        json::Value versions = json::Value::Object();
        for (const auto &o : router_.All())
            versions.Set(o.name, json::Value::String(o.pe.file_version));

        json::Value out = json::Value::Object();
        out.Set("ok", json::Value::Bool(true));
        out.Set("interpreter", json::Value::String("all"));
        out.Set("versions", std::move(versions));
        out.Set("oracles", BuildOraclesMapJson());
        out.Set("latestChecksums", BuildLatestChecksumsJson());
        if (!router_.ConfigPath().empty())
            out.Set("configPath", json::Value::String(enc::WideToUtf8(router_.ConfigPath())));
        if (!router_.ProfilesDir().empty())
            out.Set("profilesDir", json::Value::String(enc::WideToUtf8(router_.ProfilesDir())));
        if (!router_.ConfigWarnings().empty())
        {
            json::Value warns = json::Value::Array();
            for (const auto &w : router_.ConfigWarnings())
                warns.Push(json::Value::String(w));
            out.Set("configWarnings", std::move(warns));
        }
        if (rust_ahk_)
            out.Set("rustAhk", rust_ahk_->Status());
        out.Set("toolProfile", json::Value::String(tool_profile_ == ToolProfile::Compact ? "compact" : "full"));
        if (artifacts_)
        {
            ArtifactConfig ac = artifacts_->Config();
            json::Value art = json::Value::Object();
            art.Set("maxInlineBytes", json::Value::Int((int64_t)ac.max_inline_bytes));
            art.Set("maxTotalBytes", json::Value::Int((int64_t)ac.max_total_bytes));
            out.Set("artifactStore", std::move(art));
        }
        {
            uint64_t avail_b = 0, total_b = 0;
            uint64_t mem_b = isolation::ResolveElasticMemoryLimitBytes(security_.job, &avail_b, &total_b);
            json::Value sec = json::Value::Object();
            sec.Set("memoryLimit", json::Value::String(security_.job.memory_spec));
            sec.Set("resolvedMemoryLimitMB", json::Value::Int((int64_t)(mem_b / (1024ULL * 1024ULL))));
            sec.Set("availableHostRAMMB", json::Value::Int((int64_t)(avail_b / (1024ULL * 1024ULL))));
            sec.Set("totalHostRAMMB", json::Value::Int((int64_t)(total_b / (1024ULL * 1024ULL))));
            sec.Set("activeProcessLimit", json::Value::Int((int64_t)security_.job.active_process_limit));
            sec.Set("uiRestrictions", json::Value::Bool(security_.job.ui_restrictions));
            sec.Set("lockConfig", json::Value::Bool(security_.lock_config));
            sec.Set("sanitizeEnv", json::Value::Bool(security_.sanitize_env));
            sec.Set("lowIntegrity", json::Value::Bool(security_.low_integrity));
            sec.Set("isolateRustDesktop", json::Value::Bool(security_.isolate_rust_desktop));
            sec.Set("rustAhkSha256Pinned", json::Value::Bool(!security_.rust_ahk_sha256.empty()));
            out.Set("security", std::move(sec));
        }
        return out;
    }

    Oracle o;
    std::string err;
    if (!router_.Resolve(interp, o, err))
        return ErrJson(err);

    json::Value out = BuildOracleEntryJson(o);
    out.Set("ok", json::Value::Bool(true));
    out.Set("interpreter", json::Value::String(o.name));
    out.Set("versionNumber", json::Value::String(o.pe.file_version));
    return out;
}

json::Value ToolRegistry::ToolUpstreamConfig(const json::Value &args)
{
    if (!upstreams_)
        return ErrJson("UpstreamManager not initialized");
    std::string action = args.find("action") ? enc::ToLowerAscii(args.find("action")->AsString()) : std::string("list");
    if (action.empty())
        action = "list";
    if (security_.lock_config && action != "list")
        return ErrJson("upstream_config mutations disabled by --lock-config");
    std::string name = args.find("name") ? args.find("name")->AsString() : std::string();
    bool include_tools = args.find("include_tools") ? args.find("include_tools")->AsBool(false) : false;
    bool want_save = args.find("save") ? args.find("save")->AsBool(false) : false;
    std::string op_error;

    if (action == "add")
    {
        if (name.empty())
            return ErrJson("'name' is required for add");
        if (upstreams_->HubDepth() >= 2)
            return ErrJson("upstreams disabled at AHK_MCP_HUB_DEPTH >= 2 (recursion guard)");
        json::Value spec;
        if (const json::Value *sv = args.find("spec"))
        {
            if (!sv->IsObject())
                return ErrJson("'spec' must be an object");
            spec = *sv;
        }
        else
        {
            spec = json::Value::Object();
            static const char *kKeys[] = {"command", "args", "commandLine", "cwd", "env", "url", "headers",
                                          "tcp", "token", "prefix", "exposure", "include", "exclude", "type", "disabled"};
            for (const char *k : kKeys)
                if (const json::Value *v = args.find(k))
                    spec.Set(k, *v);
            if (const json::Value *v = args.find("timeout_ms")) spec.Set("timeoutMs", *v);
            if (const json::Value *v = args.find("startup_timeout_ms")) spec.Set("startupTimeoutMs", *v);
        }
        std::string err;
        if (!upstreams_->Add(name, spec, true, err) && !err.empty())
            return ErrJson(err);
        op_error = err; // registered but failed to connect
        include_tools = true;
    }
    else if (action == "remove")
    {
        if (name.empty())
            return ErrJson("'name' is required for remove");
        if (!upstreams_->Remove(name))
            return ErrJson("unknown upstream '" + name + "'");
    }
    else if (action == "restart" || action == "refresh")
    {
        std::vector<std::string> targets;
        if (!name.empty()) targets.push_back(name); else targets = upstreams_->Names();
        for (const auto &n : targets)
        {
            std::string err;
            bool ok = (action == "restart") ? upstreams_->Restart(n, err) : upstreams_->Refresh(n, err);
            if (!ok)
            {
                if (!name.empty() && err.rfind("unknown upstream", 0) == 0)
                    return ErrJson(err);
                op_error += (op_error.empty() ? "" : "; ") + n + ": " + err;
            }
        }
        include_tools = true;
    }
    else if (action != "list" && action != "save")
    {
        return ErrJson("invalid action '" + action + "': expected list | add | remove | restart | refresh | save");
    }

    bool saved = false;
    std::wstring target_cfg;
    if (want_save || action == "save")
    {
        std::string cp = args.find("config_path") ? args.find("config_path")->AsString() : std::string();
        target_cfg = !cp.empty() ? enc::Utf8ToWide(cp) : router_.ConfigPath();
        if (target_cfg.empty() && !router_.HubDir().empty())
            target_cfg = router_.HubDir() + L"\\..\\oracles.json";
        std::string err;
        if (!upstreams_->SaveToConfig(target_cfg, err))
            return ErrJson(err);
        saved = true;
    }

    json::Value out = upstreams_->StatusJson(include_tools);
    out.Set("ok", json::Value::Bool(true));
    out.Set("action", json::Value::String(action));
    out.Set("saved", json::Value::Bool(saved));
    if (saved)
        out.Set("configPath", json::Value::String(enc::WideToUtf8(target_cfg)));
    if (!op_error.empty())
        out.Set("error", json::Value::String(op_error));
    return out;
}

json::Value ToolRegistry::ToolUpstreamCall(const json::Value &args)
{
    if (!upstreams_)
        return ErrJson("UpstreamManager not initialized");
    std::string up = args.find("upstream") ? args.find("upstream")->AsString() : std::string();
    std::string tool = args.find("tool") ? args.find("tool")->AsString() : std::string();
    if (up.empty() || tool.empty())
        return ErrJson("'upstream' and 'tool' are required");
    json::Value targs = json::Value::Object();
    if (const json::Value *av = args.find("arguments"))
        if (av->IsObject()) targs = *av;
    DWORD timeout = args.find("timeout_ms") ? (DWORD)std::max<int64_t>(0, args.find("timeout_ms")->AsInt64(0)) : 0;

    json::Value res;
    std::string err;
    if (!upstreams_->CallDirect(up, tool, targs, timeout, res, err))
    {
        json::Value e = ErrJson(err);
        e.Set("upstream", json::Value::String(up));
        e.Set("tool", json::Value::String(tool));
        return e;
    }
    bool is_error = res.find("isError") && res.find("isError")->AsBool(false);
    (void)is_error;
    return FormatUpstreamCallResult(up, tool, res);
}

json::Value ToolRegistry::ToolOracleConfig(const json::Value &args)
{
    std::string action = args.find("action") ? enc::ToLowerAscii(args.find("action")->AsString()) : std::string();
    std::string oracle_name = args.find("oracle") ? args.find("oracle")->AsString() : std::string();
    const json::Value *path_val = args.find("path");
    const json::Value *sha_val = args.find("sha256");
    std::string ver_label = args.find("version") ? args.find("version")->AsString() : std::string();
    std::string upstream_url = args.find("upstream_url") ? args.find("upstream_url")->AsString()
                                                         : (args.find("upstreamUrl") ? args.find("upstreamUrl")->AsString() : std::string());
    bool adopt_current = args.find("adopt_current_hash") ? args.find("adopt_current_hash")->AsBool(false) : false;
    bool clear_path = args.find("clear_path") ? args.find("clear_path")->AsBool(false) : false;
    bool clear_hash = args.find("clear_hash") ? args.find("clear_hash")->AsBool(false) : false;
    bool reload_profiles = args.find("reload_profiles") ? args.find("reload_profiles")->AsBool(false) : false;
    bool want_save = args.find("save") ? args.find("save")->AsBool(false) : false;
    std::string cfg_path_arg = args.find("config_path") ? args.find("config_path")->AsString() : std::string();
    const json::Value *oracles_obj = args.find("oracles");
    const json::Value *hashes_obj = args.find("hashes");
    const json::Value *rust_val = args.find("rust_ahk");

    if (action.empty())
    {
        if (!oracle_name.empty() || path_val || sha_val || oracles_obj || hashes_obj || adopt_current || rust_val)
            action = (clear_path || clear_hash) ? "clear" : "set";
        else if (clear_path || clear_hash)
            action = "clear";
        else if (reload_profiles)
            action = "reload";
        else if (want_save)
            action = "save";
        else
            action = "get";
    }

    if (action != "get" && action != "set" && action != "clear" && action != "reload" && action != "save")
        return ErrJson("invalid action '" + action + "': expected get | set | clear | reload | save");
    if (security_.lock_config && action != "get")
        return ErrJson("oracle_config mutations disabled by --lock-config");

    if (action == "reload")
    {
        router_.ReloadProfiles();
        std::wstring target_cfg = !cfg_path_arg.empty() ? enc::Utf8ToWide(cfg_path_arg) : router_.ConfigPath();
        if (!cfg_path_arg.empty() || (!reload_profiles && !target_cfg.empty()))
        {
            DWORD attr = GetFileAttributesW(target_cfg.c_str());
            if (!cfg_path_arg.empty() || (attr != INVALID_FILE_ATTRIBUTES && !(attr & FILE_ATTRIBUTE_DIRECTORY)))
            {
                ConfigExtras extras;
                std::string err;
                if (!router_.LoadConfigFile(target_cfg, &extras, err, true))
                    return ErrJson(err);
                if (rust_ahk_)
                {
                    if (!extras.rust_ahk_tcp.empty())
                        rust_ahk_->ConfigureTcp(extras.rust_ahk_tcp, extras.rust_ahk_token);
                    else if (!extras.rust_ahk.empty())
                        rust_ahk_->ConfigureStdio(enc::Utf8ToWide(extras.rust_ahk));
                }
                if (dag_ && extras.pipelines.IsObject())
                    dag_->SetPresets(extras.pipelines);
                if (tool_index_ && extras.rag.IsObject())
                    tool_index_->ConfigureFromJson(extras.rag);
            }
        }
    }
    else if (action == "clear")
    {
        bool do_path = clear_path || !clear_hash;
        bool do_hash = clear_hash || !clear_path;
        if (!oracle_name.empty())
        {
            if (do_hash)
                router_.ClearHashOverride(oracle_name);
            if (do_path)
                router_.ClearOraclePath(oracle_name);
        }
        else
        {
            if (do_hash)
                router_.ClearAllHashOverrides();
            if (do_path)
                router_.ClearAllOraclePaths();
        }
    }
    else if (action == "set")
    {
        if (hashes_obj)
        {
            if (!hashes_obj->IsObject())
                return ErrJson("'hashes' must be an object");
            for (const auto &m : hashes_obj->members)
            {
                if (m.second.IsNull() || (m.second.IsString() && m.second.AsString().empty()))
                {
                    router_.ClearHashOverride(m.first);
                    continue;
                }
                std::string sha, ver, url, err;
                if (m.second.IsString())
                {
                    sha = m.second.AsString();
                }
                else if (m.second.IsObject())
                {
                    const json::Value *sv = m.second.find("sha256");
                    if (!sv || sv->IsNull() || (sv->IsString() && sv->AsString().empty()))
                    {
                        router_.ClearHashOverride(m.first);
                        continue;
                    }
                    sha = sv->AsString();
                    if (const json::Value *vv = m.second.find("version")) ver = vv->AsString();
                    if (const json::Value *uv = m.second.find("upstreamUrl")) url = uv->AsString();
                    else if (const json::Value *uv2 = m.second.find("upstream_url")) url = uv2->AsString();
                }
                else
                {
                    return ErrJson("invalid entry in 'hashes' for '" + m.first + "'");
                }
                if (!router_.SetHashOverride(m.first, sha, ver, url, err))
                    return ErrJson(err);
            }
        }

        if (oracles_obj)
        {
            if (!oracles_obj->IsObject())
                return ErrJson("'oracles' must be an object");
            for (const auto &m : oracles_obj->members)
            {
                std::string err;
                if (m.second.IsString())
                {
                    if (!router_.SetOraclePath(m.first, enc::Utf8ToWide(m.second.AsString()), err))
                        return ErrJson(err);
                    continue;
                }
                if (!m.second.IsObject())
                    return ErrJson("invalid entry in 'oracles' for '" + m.first + "'");

                std::string p_str;
                std::string ver, url;
                if (const json::Value *pv = m.second.find("path")) p_str = pv->AsString();
                if (const json::Value *vv = m.second.find("version")) ver = vv->AsString();
                if (const json::Value *uv = m.second.find("upstreamUrl")) url = uv->AsString();
                else if (const json::Value *uv2 = m.second.find("upstream_url")) url = uv2->AsString();

                if (const json::Value *sv = m.second.find("sha256"))
                {
                    if (sv->IsNull() || (sv->IsString() && sv->AsString().empty()))
                        router_.ClearHashOverride(m.first);
                    else if (!sv->IsString())
                        return ErrJson("invalid 'sha256' for oracle '" + m.first + "'");
                    else if (!router_.SetHashOverride(m.first, sv->AsString(), ver, url, err))
                        return ErrJson(err);
                }

                if (!p_str.empty())
                {
                    if (!router_.SetOraclePath(m.first, enc::Utf8ToWide(p_str), err))
                        return ErrJson(err);
                }

                bool item_adopt = m.second.find("adopt_current_hash") ? m.second.find("adopt_current_hash")->AsBool(false) : false;
                if (item_adopt)
                {
                    Oracle resolved;
                    if (!router_.Resolve(OracleRouter::CanonicalOracleName(m.first), resolved, err))
                        return ErrJson(err);
                    if (!router_.SetHashOverride(resolved.name, resolved.pe.sha256, ver, url, err))
                        return ErrJson(err);
                }
            }
        }

        if (!oracle_name.empty())
        {
            std::string err;
            if (sha_val)
            {
                if (sha_val->IsNull() || (sha_val->IsString() && sha_val->AsString().empty()))
                    router_.ClearHashOverride(oracle_name);
                else if (!sha_val->IsString())
                    return ErrJson("'sha256' must be a 64-hex string or null");
                else if (!router_.SetHashOverride(oracle_name, sha_val->AsString(), ver_label, upstream_url, err))
                    return ErrJson(err);
            }

            if (path_val)
            {
                if (path_val->IsNull() || (path_val->IsString() && path_val->AsString().empty()))
                    router_.ClearOraclePath(oracle_name);
                else if (!path_val->IsString())
                    return ErrJson("'path' must be a string or null");
                else if (!router_.SetOraclePath(oracle_name, enc::Utf8ToWide(path_val->AsString()), err))
                    return ErrJson(err);
            }

            if (adopt_current)
            {
                Oracle resolved;
                if (!router_.Resolve(OracleRouter::CanonicalOracleName(oracle_name), resolved, err))
                    return ErrJson(err);
                if (!router_.SetHashOverride(resolved.name, resolved.pe.sha256, ver_label, upstream_url, err))
                    return ErrJson(err);
            }
        }
        else
        {
            if (path_val && !path_val->IsNull() && !path_val->AsString().empty())
                return ErrJson("'path' requires 'oracle' to be specified");
            if (sha_val && !sha_val->IsNull() && !sha_val->AsString().empty())
                return ErrJson("'sha256' requires 'oracle' to be specified");
            if (adopt_current)
            {
                for (const auto &o : router_.All())
                {
                    std::string err;
                    if (!router_.SetHashOverride(o.name, o.pe.sha256, ver_label, upstream_url, err))
                        return ErrJson(err);
                }
            }
        }

        if (rust_val && rust_ahk_)
        {
            if (rust_val->IsNull() || (rust_val->IsString() && rust_val->AsString().empty()))
            {
                rust_ahk_->ConfigureStdio(L"");
            }
            else if (rust_val->IsString())
            {
                std::wstring rp = enc::Utf8ToWide(rust_val->AsString());
                DWORD attr = GetFileAttributesW(rp.c_str());
                if (attr == INVALID_FILE_ATTRIBUTES || (attr & FILE_ATTRIBUTE_DIRECTORY))
                    return ErrJson("rust_ahk binary not found: " + rust_val->AsString());
                rust_ahk_->ConfigureStdio(rp);
            }
            else
            {
                return ErrJson("'rust_ahk' must be a string path or empty/null");
            }
        }

        if (reload_profiles)
            router_.ReloadProfiles();
    }

    bool saved = false;
    if (want_save || action == "save")
    {
        std::wstring target_cfg = !cfg_path_arg.empty() ? enc::Utf8ToWide(cfg_path_arg) : router_.ConfigPath();
        if (target_cfg.empty() && !router_.HubDir().empty())
            target_cfg = router_.HubDir() + L"\\..\\oracles.json";
        std::string rust_exe_str;
        if (rust_ahk_ && !rust_ahk_->ExePath().empty())
            rust_exe_str = enc::WideToUtf8(rust_ahk_->ExePath());
        std::string save_err;
        if (!router_.SaveConfigFile(target_cfg, rust_exe_str, save_err))
            return ErrJson(save_err);
        router_.SetConfigPath(target_cfg);
        saved = true;
    }

    json::Value out = json::Value::Object();
    out.Set("ok", json::Value::Bool(true));
    out.Set("action", json::Value::String(action));
    out.Set("saved", json::Value::Bool(saved));
    if (!router_.ConfigPath().empty())
        out.Set("configPath", json::Value::String(enc::WideToUtf8(router_.ConfigPath())));
    if (!router_.ProfilesDir().empty())
        out.Set("profilesDir", json::Value::String(enc::WideToUtf8(router_.ProfilesDir())));
    out.Set("oracles", BuildOraclesMapJson());
    out.Set("hashOverrides", BuildHashOverridesJson());
    out.Set("latestChecksums", BuildLatestChecksumsJson());
    if (!router_.ConfigWarnings().empty())
    {
        json::Value warns = json::Value::Array();
        for (const auto &w : router_.ConfigWarnings())
            warns.Push(json::Value::String(w));
        out.Set("configWarnings", std::move(warns));
    }
    if (rust_ahk_)
        out.Set("rustAhk", rust_ahk_->Status());
    return out;
}

json::Value ToolRegistry::ToolCheck(const json::Value &args)
{
    const json::Value *sv = args.find("source");
    const json::Value *fv = args.find("file");
    const json::Value *iv = args.find("interpreter");

    std::string source = sv ? sv->AsString() : std::string();
    std::string file = fv ? fv->AsString() : std::string();
    std::string interp = (iv && iv->IsString() && !iv->AsString().empty()) ? iv->AsString() : "auto";

    OneShotRequest req;
    req.is_check = true;
    req.source = source;
    req.file = file;

    if (interp != "auto")
    {
        std::string rust_dialect;
        if (RustAhkClient::ParseRustOracleName(interp, rust_dialect))
        {
            if (!rust_ahk_) return ErrJson("RustAhkClient not initialized");
            std::string inline_src = source;
            if (inline_src.empty() && !file.empty() && !ReadFileUtf8ForInline(file, inline_src))
                return ErrJson("could not read file for Rust ahk check: " + file);
            json::Value r = rust_ahk_->Check(inline_src, rust_dialect);
            if (r.IsObject())
                r.Set("interpreter", json::Value::String(interp));
            return r;
        }
        Oracle o;
        std::string err;
        if (!router_.Resolve(interp, o, err))
            return ErrJson(err);
        OneShotResult r = sessions_.RunOneShot(o, req);
        return FormatCheckJson(r, o.name);
    }

    std::vector<Oracle> candidates = router_.PrimaryAutoOrder();
    if (candidates.empty())
        return ErrJson("no AutoHotkey oracles found");

    RequiresSpec rspec = OracleRouter::ParseRequires(source);
    if (rspec.found)
    {
        std::vector<Oracle> filtered;
        for (const auto &o : candidates)
        {
            if (rspec.is_v1 && (o.dialect == Dialect::V1 || o.dialect == Dialect::HV1))
                filtered.push_back(o);
            else if (rspec.is_v21_alpha && o.dialect == Dialect::V21)
                filtered.push_back(o);
            else if (rspec.is_v2 && (o.dialect == Dialect::V2 || o.dialect == Dialect::V21 || o.dialect == Dialect::HV2))
                filtered.push_back(o);
        }
        if (!filtered.empty())
        {
            OneShotResult r = sessions_.RunOneShot(filtered[0], req);
            return FormatCheckJson(r, filtered[0].name);
        }
    }

    std::vector<std::string> loads_in;
    std::vector<std::string> tried;
    OneShotResult first_fail;
    bool has_first_fail = false;
    bool has_v1_ok = false;
    bool has_v2_ok = false;
    Oracle chosen_ok;
    OneShotResult chosen_res;

    for (const auto &o : candidates)
    {
        tried.push_back(o.name);
        OneShotResult r = sessions_.RunOneShot(o, req);
        if (r.ok)
        {
            loads_in.push_back(o.name);
            if (o.IsV1()) has_v1_ok = true;
            else has_v2_ok = true;
            if (!chosen_ok.available)
            {
                chosen_ok = o;
                chosen_res = r;
            }
        }
        else if (!has_first_fail)
        {
            first_fail = r;
            has_first_fail = true;
        }
    }

    if (!loads_in.empty())
    {
        json::Value out = FormatCheckJson(chosen_res, chosen_ok.name);
        json::Value li = json::Value::Array();
        for (const auto &n : loads_in)
            li.Push(json::Value::String(n));
        out.Set("loads_in", std::move(li));
        if (has_v1_ok && has_v2_ok)
            out.Set("ambiguous", json::Value::Bool(true));
        return out;
    }

    json::Value out = FormatCheckJson(first_fail, candidates[0].name);
    json::Value tr = json::Value::Array();
    for (const auto &n : tried)
        tr.Push(json::Value::String(n));
    out.Set("tried", std::move(tr));
    return out;
}

json::Value ToolRegistry::ToolRun(const json::Value &args)
{
    const json::Value *sv = args.find("source");
    const json::Value *fv = args.find("file");
    const json::Value *iv = args.find("interpreter");
    const json::Value *av = args.find("args");
    const json::Value *inv = args.find("stdin");
    const json::Value *cwdv = args.find("cwd");
    const json::Value *envv = args.find("env");
    const json::Value *tov = args.find("timeout_ms");
    const json::Value *trv = args.find("trace");

    OneShotRequest req;
    req.is_check = false;
    req.source = sv ? sv->AsString() : std::string();
    req.file = fv ? fv->AsString() : std::string();
    if (av && av->IsArray())
        for (const auto &item : av->items)
            if (item.IsString())
                req.args.push_back(item.AsString());
    if (inv && inv->IsString()) req.stdin_data = inv->AsString();
    if (cwdv && cwdv->IsString()) req.cwd = cwdv->AsString();
    if (envv && envv->IsObject()) req.env = *envv;
    if (tov && tov->IsNumber() && tov->AsInt64(0) > 0) req.timeout_ms = (DWORD)tov->AsInt64(60000);
    if (trv && trv->IsBool()) req.trace = trv->AsBool(false);
    if (const json::Value *rgv = args.find("render_gui"))
        if (rgv->IsBool()) req.render_gui = rgv->AsBool(false);
    req.win32_categories_mask = ParseWin32MaskArg(args.find("win32_categories"));
    if (req.win32_categories_mask != 0)
        req.trace = true;

    std::string interp = (iv && iv->IsString() && !iv->AsString().empty()) ? iv->AsString() : "auto";
    {
        std::string rust_dialect;
        if (RustAhkClient::ParseRustOracleName(interp, rust_dialect))
        {
            if (!rust_ahk_) return ErrJson("RustAhkClient not initialized");
            std::string inline_src = req.source;
            if (inline_src.empty() && !req.file.empty() && !ReadFileUtf8ForInline(req.file, inline_src))
                return ErrJson("could not read file for Rust ahk run: " + req.file);
            uint32_t cap = 0;
            if (const json::Value *cv = args.find("trace_capacity"))
                if (cv->IsNumber() && cv->AsInt64(0) > 0)
                    cap = (uint32_t)cv->AsInt64(0);
            json::Value r = rust_ahk_->Run(inline_src, rust_dialect, req.args, req.trace, cap);
            if (r.IsObject())
                r.Set("interpreter", json::Value::String(interp));
            return r;
        }
    }
    Oracle chosen;
    if (interp == "auto")
    {
        json::Value chk = ToolCheck(args);
        const json::Value *chosen_name = chk.find("interpreter");
        if (!chk.find("ok") || !chk.find("ok")->AsBool(false))
        {
            std::vector<Oracle> cands = router_.PrimaryAutoOrder();
            if (cands.empty()) return chk;
            chosen = cands[0];
        }
        else if (chosen_name)
        {
            std::string err;
            if (!router_.Resolve(chosen_name->AsString(), chosen, err))
                return ErrJson(err);
        }
    }
    else
    {
        std::string err;
        if (!router_.Resolve(interp, chosen, err))
            return ErrJson(err);
    }

    OneShotResult r = sessions_.RunOneShot(chosen, req);
    if (!r.started)
        return ErrJson(r.error_message);

    json::Value out = json::Value::Object();
    out.Set("ok", json::Value::Bool(true));
    out.Set("interpreter", json::Value::String(chosen.name));
    out.Set("output", json::Value::String(r.output));
    out.Set("code", json::Value::Int((int64_t)(int)r.exit_code));
    out.Set("hung", json::Value::Bool(r.hung));
    out.Set("died", json::Value::Bool(r.died));
    if (r.died)
    {
        out.Set("faultCode", json::Value::String(r.fault_code));
        if (!r.crash_report.IsNull())
            out.Set("crashReport", r.crash_report);
    }
    out.Set("desktopLeaks", json::Value::Int(r.desktop_leaks));
    if (r.peak_memory_bytes > 0)
        out.Set("peakMemoryMB", json::Value::Double((double)r.peak_memory_bytes / (1024.0 * 1024.0)));

    json::Value errs = json::Value::Array();
    for (const auto &e : r.errors) errs.Push(json::Value::String(e));
    out.Set("errors", std::move(errs));

    json::Value warns = json::Value::Array();
    for (const auto &w : r.warnings) warns.Push(json::Value::String(w));
    out.Set("warnings", std::move(warns));

    json::Value dlgs = json::Value::Array();
    for (const auto &d : r.dialogs) dlgs.Push(d);
    out.Set("dialogs", std::move(dlgs));

    if (req.trace)
    {
        if (!r.trace.IsNull()) out.Set("trace", r.trace);
        if (!r.profile.IsNull()) out.Set("profile", r.profile);
    }

    return out;
}

json::Value ToolRegistry::ToolDebugLaunch(const json::Value &args)
{
    const json::Value *sv = args.find("source");
    const json::Value *fv = args.find("file");
    const json::Value *iv = args.find("interpreter");
    const json::Value *av = args.find("args");
    const json::Value *cwdv = args.find("cwd");
    const json::Value *envv = args.find("env");
    const json::Value *sev = args.find("stop_on_entry");
    const json::Value *hdv = args.find("headless");
    const json::Value *trv = args.find("trace");

    DebugLaunchRequest req;
    req.source = sv ? sv->AsString() : std::string();
    req.file = fv ? fv->AsString() : std::string();
    if (req.source.empty() && req.file.empty())
        return ErrJson("either 'source' or 'file' is required");

    if (av && av->IsArray())
        for (const auto &item : av->items)
            if (item.IsString())
                req.args.push_back(item.AsString());
    if (cwdv && cwdv->IsString()) req.cwd = cwdv->AsString();
    if (envv && envv->IsObject()) req.env = *envv;
    if (sev && sev->IsBool()) req.stop_on_entry = sev->AsBool(true);
    if (hdv && hdv->IsBool()) req.headless = hdv->AsBool(true);
    if (const json::Value *sdv = args.find("suppress_dialogs"))
        if (sdv->IsBool()) req.suppress_dialogs = sdv->AsBool(true);
    if (const json::Value *rgv = args.find("render_gui"))
        if (rgv->IsBool()) req.render_gui = rgv->AsBool(false);
    if (trv && trv->IsBool()) req.trace_enabled = trv->AsBool(false);

    std::string interp = (iv && iv->IsString() && !iv->AsString().empty()) ? iv->AsString() : "auto";
    {
        std::string rust_dialect;
        if (RustAhkClient::ParseRustOracleName(interp, rust_dialect))
        {
            if (!rust_ahk_)
                return ErrJson("RustAhkClient not initialized");
            std::wstring exe = rust_ahk_->ExePath();
            if (exe.empty())
                return ErrJson("debug_launch requires local Rust ahk executable (--rust-ahk or auto-discovered), not TCP-only mode");
            std::shared_ptr<DebugSession> sess;
            std::string err;
            if (!sessions_.LaunchRustDebug(exe, interp, rust_dialect, req, sess, err))
                return ErrJson(err);
            json::Value out = sess->SnapshotSummary();
            out.Set("ok", json::Value::Bool(true));
            if (req.stop_on_entry && sess->dbgp)
            {
                std::vector<DbgpStackFrame> frames;
                std::string serr;
                if (sess->dbgp->GetStack(frames, serr) && !frames.empty())
                    out.Set("frame", FrameToJson(frames[0]));
            }
            return out;
        }
    }
    Oracle chosen;
    if (interp == "auto")
    {
        std::vector<Oracle> cands = router_.PrimaryAutoOrder();
        if (cands.empty())
            return ErrJson("no AutoHotkey oracles found");
        chosen = cands[0];
        if (!req.source.empty())
        {
            RequiresSpec rspec = OracleRouter::ParseRequires(req.source);
            if (rspec.found)
            {
                for (const auto &o : cands)
                {
                    if ((rspec.is_v1 && o.IsV1()) ||
                        (rspec.is_v21_alpha && o.dialect == Dialect::V21) ||
                        (rspec.is_v2 && !o.IsV1()))
                    {
                        chosen = o;
                        break;
                    }
                }
            }
        }
    }
    else
    {
        std::string err;
        if (!router_.Resolve(interp, chosen, err))
            return ErrJson(err);
    }

    std::shared_ptr<DebugSession> sess;
    std::string err;
    if (!sessions_.LaunchDebug(chosen, req, sess, err))
        return ErrJson(err);

    json::Value out = sess->SnapshotSummary();
    out.Set("ok", json::Value::Bool(true));

    if (req.stop_on_entry && sess->dbgp)
    {
        std::vector<DbgpStackFrame> frames;
        std::string serr;
        if (sess->dbgp->GetStack(frames, serr) && !frames.empty())
            out.Set("frame", FrameToJson(frames[0]));
    }
    return out;
}

json::Value ToolRegistry::ToolDebugTerminate(const json::Value &args)
{
    const json::Value *sidv = args.find("session_id");
    std::string sid = sidv ? sidv->AsString() : std::string();
    if (sid.empty())
        return ErrJson("session_id is required");
    json::Value summary;
    std::string err;
    if (!sessions_.TerminateSession(sid, summary, err))
        return ErrJson(err);
    summary.Set("ok", json::Value::Bool(true));
    return summary;
}

json::Value ToolRegistry::ToolDebugSessions(const json::Value &)
{
    json::Value arr = json::Value::Array();
    for (const auto &s : sessions_.ListSessions())
        arr.Push(s->SnapshotSummary());
    json::Value out = json::Value::Object();
    out.Set("ok", json::Value::Bool(true));
    out.Set("sessions", std::move(arr));
    return out;
}

json::Value ToolRegistry::ToolDebugContinue(const json::Value &args)
{
    const json::Value *sidv = args.find("session_id");
    std::string sid = sidv ? sidv->AsString() : std::string();
    auto s = sessions_.GetSession(sid);
    if (!s) return ErrJson("unknown debug session: " + sid);
    if (!s->dbgp || !s->dbgp->IsConnected())
        return ErrJson("debugger is not connected (session state: " + s->state + ")");

    DWORD wait_ms = 5000;
    if (const json::Value *wv = args.find("wait_ms"))
        if (wv->IsNumber() && wv->AsInt64(5000) >= 0)
            wait_ms = (DWORD)wv->AsInt64(5000);

    bool paused = false;
    std::string status, reason, err;
    if (!s->dbgp->Continue("run", wait_ms, paused, status, reason, err))
        return ErrJson(err);

    json::Value out = s->SnapshotSummary();
    out.Set("ok", json::Value::Bool(true));
    out.Set("paused", json::Value::Bool(paused));
    if (!status.empty()) out.Set("dbgpStatus", json::Value::String(status));
    if (!reason.empty()) out.Set("reason", json::Value::String(reason));

    if (paused && (status == "break"))
    {
        std::vector<DbgpStackFrame> frames;
        std::string serr;
        if (s->dbgp->GetStack(frames, serr) && !frames.empty())
            out.Set("frame", FrameToJson(frames[0]));
    }
    {
        std::lock_guard<std::mutex> lock(s->mu);
        out.Set("output", json::Value::String(s->stdout_buf));
        out.Set("stderr", json::Value::String(s->stderr_buf));
    }
    return out;
}

json::Value ToolRegistry::ToolDebugPause(const json::Value &args)
{
    const json::Value *sidv = args.find("session_id");
    std::string sid = sidv ? sidv->AsString() : std::string();
    auto s = sessions_.GetSession(sid);
    if (!s) return ErrJson("unknown debug session: " + sid);
    if (!s->dbgp || !s->dbgp->IsConnected())
        return ErrJson("debugger is not connected");

    if (!s->dbgp->Pause(5000))
        return ErrJson("break command timed out");

    json::Value out = s->SnapshotSummary();
    out.Set("ok", json::Value::Bool(true));
    std::vector<DbgpStackFrame> frames;
    std::string serr;
    if (s->dbgp->GetStack(frames, serr) && !frames.empty())
        out.Set("frame", FrameToJson(frames[0]));
    return out;
}

json::Value ToolRegistry::ToolDebugStep(const json::Value &args)
{
    const json::Value *sidv = args.find("session_id");
    std::string sid = sidv ? sidv->AsString() : std::string();
    auto s = sessions_.GetSession(sid);
    if (!s) return ErrJson("unknown debug session: " + sid);
    if (!s->dbgp || !s->dbgp->IsConnected())
        return ErrJson("debugger is not connected");

    const json::Value *mv = args.find("mode");
    std::string mode = (mv && mv->IsString() && !mv->AsString().empty()) ? mv->AsString() : "over";
    std::string dbgp_cmd = "step_over";
    if (mode == "into" || mode == "step_into") dbgp_cmd = "step_into";
    else if (mode == "out" || mode == "step_out") dbgp_cmd = "step_out";
    else if (mode != "over" && mode != "step_over")
        return ErrJson("invalid step mode: " + mode);

    DWORD wait_ms = 10000;
    if (const json::Value *wv = args.find("wait_ms"))
        if (wv->IsNumber() && wv->AsInt64(10000) > 0)
            wait_ms = (DWORD)wv->AsInt64(10000);

    bool paused = false;
    std::string status, reason, err;
    if (!s->dbgp->Continue(dbgp_cmd, wait_ms, paused, status, reason, err))
        return ErrJson(err);

    json::Value out = s->SnapshotSummary();
    out.Set("ok", json::Value::Bool(true));
    out.Set("paused", json::Value::Bool(paused));
    if (paused && status == "break")
    {
        std::vector<DbgpStackFrame> frames;
        std::string serr;
        if (s->dbgp->GetStack(frames, serr) && !frames.empty())
            out.Set("frame", FrameToJson(frames[0]));
    }
    return out;
}

json::Value ToolRegistry::ToolBreakpointSet(const json::Value &args)
{
    const json::Value *sidv = args.find("session_id");
    std::string sid = sidv ? sidv->AsString() : std::string();
    auto s = sessions_.GetSession(sid);
    if (!s) return ErrJson("unknown debug session: " + sid);
    if (!s->dbgp || !s->dbgp->IsConnected())
        return ErrJson("debugger is not connected");

    const json::Value *tv = args.find("type");
    std::string type = (tv && tv->IsString() && !tv->AsString().empty()) ? tv->AsString() : "line";
    bool enabled = args.find("enabled") ? args.find("enabled")->AsBool(true) : true;
    bool temporary = args.find("temporary") ? args.find("temporary")->AsBool(false) : false;

    int bp_id = 0;
    std::string err;
    if (type == "exception")
    {
        if (!s->dbgp->SetExceptionBreakpoint(temporary, enabled, bp_id, err))
            return ErrJson(err);
    }
    else if (type == "line")
    {
        const json::Value *lv = args.find("line");
        int line = lv ? (int)lv->AsInt64(0) : 0;
        if (line < 1)
            return ErrJson("line must be >= 1");
        std::string file = args.find("file") ? args.find("file")->AsString() : std::string();
        if (file.empty())
            file = enc::WideToUtf8(s->script_path);
        if (!s->dbgp->SetLineBreakpoint(file, line, temporary, enabled, bp_id, err))
            return ErrJson(err);

        std::string cond = args.find("condition") ? args.find("condition")->AsString() : std::string();
        std::string hc = args.find("hit_condition") ? args.find("hit_condition")->AsString() : std::string();
        int64_t hv = args.find("hit_value") ? args.find("hit_value")->AsInt64(0) : 0;
        std::string logmsg = args.find("log_message") ? args.find("log_message")->AsString() : std::string();
        if (!cond.empty() || !hc.empty() || !logmsg.empty())
        {
            json::Value rule = json::Value::Object();
            rule.Set("cmd", json::Value::String("bp_rule_set"));
            rule.Set("id_bp", json::Value::Int(bp_id));
            rule.Set("file", json::Value::String(file));
            rule.Set("line", json::Value::Int(line));
            rule.Set("condition", json::Value::String(cond));
            rule.Set("hitCondition", json::Value::String(hc));
            rule.Set("hitValue", json::Value::Int(hv));
            rule.Set("logMessage", json::Value::String(logmsg));
            json::Value reply;
            s->PayloadRpc(rule, reply, 3000);
        }
    }
    else
    {
        return ErrJson("unsupported breakpoint type: " + type);
    }

    json::Value out = json::Value::Object();
    out.Set("ok", json::Value::Bool(true));
    out.Set("id", json::Value::Int(bp_id));
    out.Set("type", json::Value::String(type));
    out.Set("state", json::Value::String(enabled ? "enabled" : "disabled"));
    return out;
}

json::Value ToolRegistry::ToolBreakpointList(const json::Value &args)
{
    const json::Value *sidv = args.find("session_id");
    std::string sid = sidv ? sidv->AsString() : std::string();
    auto s = sessions_.GetSession(sid);
    if (!s) return ErrJson("unknown debug session: " + sid);
    if (!s->dbgp || !s->dbgp->IsConnected())
        return ErrJson("debugger is not connected");

    std::vector<DbgpBreakpoint> bps;
    std::string err;
    if (!s->dbgp->ListBreakpoints(bps, err))
        return ErrJson(err);

    json::Value arr = json::Value::Array();
    for (const auto &b : bps)
    {
        json::Value item = json::Value::Object();
        item.Set("id", json::Value::Int(b.id));
        item.Set("type", json::Value::String(b.type));
        item.Set("state", json::Value::String(b.state));
        if (!b.filename.empty()) item.Set("file", json::Value::String(b.filename));
        if (b.lineno > 0) item.Set("line", json::Value::Int(b.lineno));
        arr.Push(std::move(item));
    }
    json::Value out = json::Value::Object();
    out.Set("ok", json::Value::Bool(true));
    out.Set("breakpoints", std::move(arr));
    return out;
}

json::Value ToolRegistry::ToolBreakpointRemove(const json::Value &args)
{
    const json::Value *sidv = args.find("session_id");
    std::string sid = sidv ? sidv->AsString() : std::string();
    auto s = sessions_.GetSession(sid);
    if (!s) return ErrJson("unknown debug session: " + sid);
    if (!s->dbgp || !s->dbgp->IsConnected())
        return ErrJson("debugger is not connected");

    int id = args.find("id") ? (int)args.find("id")->AsInt64(0) : 0;
    std::string err;
    if (!s->dbgp->RemoveBreakpoint(id, err))
        return ErrJson(err);

    json::Value rcmd = json::Value::Object();
    rcmd.Set("cmd", json::Value::String("bp_rule_remove"));
    rcmd.Set("id_bp", json::Value::Int(id));
    json::Value rrep;
    s->PayloadRpc(rcmd, rrep, 2000);

    json::Value out = json::Value::Object();
    out.Set("ok", json::Value::Bool(true));
    out.Set("id", json::Value::Int(id));
    return out;
}

json::Value ToolRegistry::ToolBreakpointUpdate(const json::Value &args)
{
    const json::Value *sidv = args.find("session_id");
    std::string sid = sidv ? sidv->AsString() : std::string();
    auto s = sessions_.GetSession(sid);
    if (!s) return ErrJson("unknown debug session: " + sid);
    if (!s->dbgp || !s->dbgp->IsConnected())
        return ErrJson("debugger is not connected");

    int id = args.find("id") ? (int)args.find("id")->AsInt64(0) : 0;
    std::string state = args.find("state") ? args.find("state")->AsString() : std::string();
    int line = args.find("line") ? (int)args.find("line")->AsInt64(0) : 0;
    std::string err;
    if (!s->dbgp->UpdateBreakpoint(id, state, line, err))
        return ErrJson(err);

    json::Value out = json::Value::Object();
    out.Set("ok", json::Value::Bool(true));
    out.Set("id", json::Value::Int(id));
    return out;
}

json::Value ToolRegistry::ToolStackGet(const json::Value &args)
{
    const json::Value *sidv = args.find("session_id");
    std::string sid = sidv ? sidv->AsString() : std::string();
    auto s = sessions_.GetSession(sid);
    if (!s) return ErrJson("unknown debug session: " + sid);
    if (!s->dbgp || !s->dbgp->IsConnected())
        return ErrJson("debugger is not connected");

    std::vector<DbgpStackFrame> frames;
    std::string err;
    if (!s->dbgp->GetStack(frames, err))
        return ErrJson(err);

    json::Value arr = json::Value::Array();
    for (const auto &f : frames)
        arr.Push(FrameToJson(f));

    json::Value out = json::Value::Object();
    out.Set("ok", json::Value::Bool(true));
    out.Set("frames", std::move(arr));
    return out;
}

json::Value ToolRegistry::ToolVarsGet(const json::Value &args)
{
    const json::Value *sidv = args.find("session_id");
    std::string sid = sidv ? sidv->AsString() : std::string();
    auto s = sessions_.GetSession(sid);
    if (!s) return ErrJson("unknown debug session: " + sid);
    if (!s->dbgp || !s->dbgp->IsConnected())
        return ErrJson("debugger is not connected");

    std::string ctx = args.find("context") ? args.find("context")->AsString() : "local";
    int depth = args.find("depth") ? (int)args.find("depth")->AsInt64(0) : 0;
    std::string name = args.find("name") ? args.find("name")->AsString() : std::string();

    if (!name.empty())
    {
        int ctx_id = (ctx == "global") ? 1 : 0;
        DbgpProperty prop;
        std::string err;
        if (!s->dbgp->GetProperty(name, ctx_id, depth, prop, err))
            return ErrJson(err);
        json::Value out = json::Value::Object();
        out.Set("ok", json::Value::Bool(true));
        out.Set("variable", PropertyToJson(prop));
        return out;
    }

    json::Value out = json::Value::Object();
    out.Set("ok", json::Value::Bool(true));
    if (ctx == "local" || ctx == "all")
    {
        std::vector<DbgpProperty> locals;
        std::string err;
        if (!s->dbgp->GetContext(0, depth, locals, err))
            return ErrJson(err);
        json::Value arr = json::Value::Array();
        for (const auto &p : locals) arr.Push(PropertyToJson(p));
        out.Set("locals", std::move(arr));
    }
    if (ctx == "global" || ctx == "all")
    {
        std::vector<DbgpProperty> globals;
        std::string err;
        if (!s->dbgp->GetContext(1, depth, globals, err))
            return ErrJson(err);
        json::Value arr = json::Value::Array();
        for (const auto &p : globals) arr.Push(PropertyToJson(p));
        out.Set("globals", std::move(arr));
    }
    return out;
}

json::Value ToolRegistry::ToolVarSet(const json::Value &args)
{
    const json::Value *sidv = args.find("session_id");
    std::string sid = sidv ? sidv->AsString() : std::string();
    auto s = sessions_.GetSession(sid);
    if (!s) return ErrJson("unknown debug session: " + sid);
    if (!s->dbgp || !s->dbgp->IsConnected())
        return ErrJson("debugger is not connected");

    std::string name = args.find("name") ? args.find("name")->AsString() : std::string();
    std::string value = args.find("value") ? args.find("value")->AsString() : std::string();
    std::string type = args.find("type") ? args.find("type")->AsString() : "string";
    if (type.empty()) type = "string";
    std::string ctx = args.find("context") ? args.find("context")->AsString() : "local";
    int ctx_id = (ctx == "global") ? 1 : 0;
    int depth = args.find("depth") ? (int)args.find("depth")->AsInt64(0) : 0;

    std::string err;
    if (!s->dbgp->SetProperty(name, ctx_id, depth, type, value, err))
        return ErrJson(err);

    json::Value out = json::Value::Object();
    out.Set("ok", json::Value::Bool(true));
    out.Set("name", json::Value::String(name));
    out.Set("value", json::Value::String(value));
    out.Set("type", json::Value::String(type));
    return out;
}

json::Value ToolRegistry::ToolTraceControl(const json::Value &args)
{
    std::string sid = args.find("session_id") ? args.find("session_id")->AsString() : std::string();
    auto s = sessions_.GetSession(sid);
    if (!s) return ErrJson("unknown debug session: " + sid);

    json::Value cmd = json::Value::Object();
    cmd.Set("cmd", json::Value::String("trace_control"));
    if (const json::Value *v = args.find("enabled")) cmd.Set("enabled", *v);
    if (const json::Value *v = args.find("clear")) cmd.Set("clear", *v);
    if (const json::Value *v = args.find("capacity")) cmd.Set("capacity", *v);
    if (const json::Value *v = args.find("trace_calls")) cmd.Set("traceCalls", *v);
    if (const json::Value *v = args.find("win32_categories")) cmd.Set("win32Categories", *v);
    json::Value reply;
    if (!s->PayloadRpc(cmd, reply, 5000))
        return ErrJson("payload did not answer trace_control");
    return reply;
}

json::Value ToolRegistry::ToolTraceRead(const json::Value &args)
{
    std::string sid = args.find("session_id") ? args.find("session_id")->AsString() : std::string();
    auto s = sessions_.GetSession(sid);
    if (!s) return ErrJson("unknown debug session: " + sid);

    json::Value cmd = json::Value::Object();
    cmd.Set("cmd", json::Value::String("trace_read"));
    if (const json::Value *v = args.find("since_seq")) cmd.Set("sinceSeq", *v);
    if (const json::Value *v = args.find("max_events")) cmd.Set("maxEvents", *v);
    if (const json::Value *v = args.find("file_filter")) cmd.Set("fileFilter", *v);
    if (const json::Value *v = args.find("kind_filter")) cmd.Set("kindFilter", *v);
    json::Value reply;
    if (s->PayloadRpc(cmd, reply, 5000))
        return reply;

    for (int wait_try = 0; wait_try < 25; ++wait_try)
    {
        {
            std::lock_guard<std::mutex> lock(s->mu);
            if (!s->final_trace.IsNull())
                return s->final_trace;
        }
        Sleep(10);
    }
    return ErrJson("payload did not answer trace_read");
}

json::Value ToolRegistry::ToolProfileGet(const json::Value &args)
{
    std::string sid = args.find("session_id") ? args.find("session_id")->AsString() : std::string();
    auto s = sessions_.GetSession(sid);
    if (!s) return ErrJson("unknown debug session: " + sid);

    json::Value cmd = json::Value::Object();
    cmd.Set("cmd", json::Value::String("profile_get"));
    json::Value reply;
    if (s->PayloadRpc(cmd, reply, 5000))
        return reply;

    for (int wait_try = 0; wait_try < 25; ++wait_try)
    {
        {
            std::lock_guard<std::mutex> lock(s->mu);
            if (!s->final_profile.IsNull())
                return s->final_profile;
        }
        Sleep(10);
    }
    return ErrJson("payload did not answer profile_get");
}

json::Value ToolRegistry::ToolDebugAttach(const json::Value &args)
{
    DebugAttachRequest req;
    req.pid = args.find("pid") ? (DWORD)args.find("pid")->AsInt64(0) : 0;
    if (args.find("pause_on_attach"))
        req.pause_on_attach = args.find("pause_on_attach")->AsBool(true);
    if (args.find("trace"))
        req.trace_enabled = args.find("trace")->AsBool(false);
    if (args.find("trace_capacity"))
        req.trace_capacity = (uint32_t)args.find("trace_capacity")->AsInt64(0);
    if (args.find("suppress_dialogs"))
        req.suppress_dialogs = args.find("suppress_dialogs")->AsBool(true);
    if (args.find("render_gui"))
        req.render_gui = args.find("render_gui")->AsBool(true);

    std::shared_ptr<DebugSession> sess;
    std::string err;
    if (!sessions_.AttachDebug(req, sess, err))
        return ErrJson(err);

    json::Value out = sess->SnapshotSummary();
    out.Set("ok", json::Value::Bool(true));
    out.Set("attached", json::Value::Bool(true));
    out.Set("dbgpConnected", json::Value::Bool(sess->dbgp && sess->dbgp->IsConnected()));
    if (sess->dbgp && sess->dbgp->IsConnected())
    {
        std::vector<DbgpStackFrame> frames;
        std::string serr;
        if (sess->dbgp->GetStack(frames, serr) && !frames.empty())
            out.Set("frame", FrameToJson(frames[0]));
    }
    return out;
}

json::Value ToolRegistry::ToolDebugDetach(const json::Value &args)
{
    std::string sid = args.find("session_id") ? args.find("session_id")->AsString() : std::string();
    json::Value summary;
    std::string err;
    if (!sessions_.DetachSession(sid, summary, err))
        return ErrJson(err);
    summary.Set("ok", json::Value::Bool(true));
    return summary;
}

json::Value ToolRegistry::ToolSymbolsList(const json::Value &args)
{
    std::string sid = args.find("session_id") ? args.find("session_id")->AsString() : std::string();
    auto s = sessions_.GetSession(sid);
    if (!s) return ErrJson("unknown debug session: " + sid);

    json::Value cmd = json::Value::Object();
    cmd.Set("cmd", json::Value::String("symbols_list"));
    json::Value reply;
    if (!s->PayloadRpc(cmd, reply, 5000))
        return ErrJson("payload did not answer symbols_list");

    std::string filter = args.find("filter") ? enc::ToLowerAscii(args.find("filter")->AsString()) : std::string();
    if (!filter.empty())
    {
        auto filter_arr = [&](const char *key) {
            if (const json::Value *arr = reply.find(key))
            {
                if (arr->IsArray())
                {
                    json::Value kept = json::Value::Array();
                    for (const auto &item : arr->items)
                    {
                        const json::Value *nv = item.find("name");
                        if (nv && enc::ToLowerAscii(nv->AsString()).find(filter) != std::string::npos)
                            kept.Push(item);
                    }
                    reply.Set(key, std::move(kept));
                }
            }
        };
        filter_arr("functions");
        filter_arr("globals");
    }
    return reply;
}

json::Value ToolRegistry::ToolRuntimeInspect(const json::Value &args)
{
    std::string sid = args.find("session_id") ? args.find("session_id")->AsString() : std::string();
    auto s = sessions_.GetSession(sid);
    if (!s) return ErrJson("unknown debug session: " + sid);

    json::Value cmd = json::Value::Object();
    cmd.Set("cmd", json::Value::String("runtime_inspect"));
    std::string aspect = args.find("aspect") ? args.find("aspect")->AsString() : "all";
    cmd.Set("aspect", json::Value::String(aspect));
    json::Value reply;
    if (!s->PayloadRpc(cmd, reply, 5000))
        return ErrJson("payload did not answer runtime_inspect");
    return reply;
}

json::Value ToolRegistry::ToolGuiRender(const json::Value &args)
{
    std::string sid = args.find("session_id") ? args.find("session_id")->AsString() : std::string();
    auto s = sessions_.GetSession(sid);
    if (!s) return ErrJson("unknown debug session: " + sid);

    std::string action = args.find("action") ? enc::ToLowerAscii(args.find("action")->AsString()) : "list";
    if (action.empty())
        action = "list";
    if (action != "list" && action != "inspect" && action != "show" && action != "hide" && action != "configure")
        return ErrJson("invalid action '" + action + "': expected list | inspect | show | hide | configure");

    if (s->pipe_srv == INVALID_HANDLE_VALUE)
    {
        json::Value out = json::Value::Object();
        out.Set("ok", json::Value::Bool(true));
        out.Set("sessionId", json::Value::String(s->id));
        out.Set("interpreter", json::Value::String(s->oracle.name));
        out.Set("action", json::Value::String(action));
        {
            std::lock_guard<std::mutex> lock(s->mu);
            out.Set("headless", json::Value::Bool(s->headless));
            out.Set("renderGui", json::Value::Bool(s->render_gui));
            out.Set("suppressDialogs", json::Value::Bool(s->suppress_dialogs));
            json::Value dlgs = json::Value::Array();
            dlgs.items = s->dialogs;
            out.Set("dialogs", std::move(dlgs));
        }
        out.Set("windows", json::Value::Array());
        out.Set("note", json::Value::String("Rust debug session keeps GUI state in memory when render_gui=false; live ShowWindow toggle applies to injected vanilla sessions."));
        return out;
    }

    json::Value cmd = json::Value::Object();
    cmd.Set("cmd", json::Value::String("gui_render"));
    cmd.Set("action", json::Value::String(action));
    if (const json::Value *hv = args.find("hwnd"))
        cmd.Set("hwnd", *hv);
    if (const json::Value *rv = args.find("render_gui"))
        if (rv->IsBool())
            cmd.Set("renderGui", *rv);
    if (const json::Value *sdv = args.find("suppress_dialogs"))
        if (sdv->IsBool())
            cmd.Set("suppressDialogs", *sdv);

    json::Value reply;
    if (!s->PayloadRpc(cmd, reply, 5000))
        return ErrJson("payload did not answer gui_render");

    if (action == "configure")
    {
        std::lock_guard<std::mutex> lock(s->mu);
        if (const json::Value *rv = reply.find("renderGui"))
            s->render_gui = rv->AsBool(s->render_gui);
        if (const json::Value *sdv = reply.find("suppressDialogs"))
            s->suppress_dialogs = sdv->AsBool(s->suppress_dialogs);
    }
    return reply;
}

json::Value ToolRegistry::ToolEval(const json::Value &args)
{
    std::string sid = args.find("session_id") ? args.find("session_id")->AsString() : std::string();
    auto s = sessions_.GetSession(sid);
    if (!s) return ErrJson("unknown debug session: " + sid);

    std::string expr = args.find("expr") ? args.find("expr")->AsString() : std::string();
    if (expr.empty())
        return ErrJson("expr must not be empty");

    bool paused_dbgp = false;
    {
        std::lock_guard<std::mutex> lock(s->mu);
        paused_dbgp = (s->state == "paused") && s->dbgp && s->dbgp->IsConnected();
    }

    auto looks_like_var_or_prop = [](const std::string &e) {
        if (e.empty()) return false;
        for (unsigned char c : e)
        {
            if (!(isalnum(c) || c == '_' || c == '.' || c == '[' || c == ']'))
                return false;
        }
        return true;
    };

    if (paused_dbgp && looks_like_var_or_prop(expr))
    {
        bool explicit_ctx = (args.find("context") != nullptr);
        std::string ctx = explicit_ctx ? args.find("context")->AsString() : "local";
        int depth = args.find("depth") ? (int)args.find("depth")->AsInt64(0) : 0;
        int ctx_id = (ctx == "global") ? 1 : 0;
        DbgpProperty prop;
        std::string perr;
        bool ok = s->dbgp->GetProperty(expr, ctx_id, depth, prop, perr);
        if (!ok && !explicit_ctx && ctx_id == 0)
            ok = s->dbgp->GetProperty(expr, 1, depth, prop, perr);
        if (ok)
        {
            json::Value out = json::Value::Object();
            out.Set("ok", json::Value::Bool(true));
            out.Set("expr", json::Value::String(expr));
            out.Set("type", json::Value::String(prop.type));
            if (prop.type == "Integer")
                out.Set("value", json::Value::Int((int64_t)strtoll(prop.value.c_str(), nullptr, 0)));
            else if (prop.type == "Float")
                out.Set("value", json::Value::Double(strtod(prop.value.c_str(), nullptr)));
            else
                out.Set("value", json::Value::String(prop.value));
            out.Set("property", PropertyToJson(prop));
            return out;
        }
    }

    json::Value cmd = json::Value::Object();
    cmd.Set("cmd", json::Value::String("eval"));
    cmd.Set("expr", json::Value::String(expr));
    cmd.Set("defer", json::Value::Bool(paused_dbgp));

    json::Value reply;
    if (!s->PayloadRpc(cmd, reply, 5000))
        return ErrJson("payload did not answer eval");

    if (paused_dbgp && reply.find("deferred") && reply.find("deferred")->AsBool(false))
    {
        int64_t ticket = reply.find("ticket") ? reply.find("ticket")->AsInt64(0) : 0;
        XmlNode st_resp;
        s->dbgp->Command("status", st_resp, 4000);
        json::Value col = json::Value::Object();
        col.Set("cmd", json::Value::String("safepoint_collect"));
        col.Set("ticket", json::Value::Int(ticket));
        if (!s->PayloadRpc(col, reply, 5000))
            return ErrJson("payload did not answer safepoint_collect for eval");
    }
    return reply;
}

json::Value ToolRegistry::ToolCall(const json::Value &args)
{
    std::string sid = args.find("session_id") ? args.find("session_id")->AsString() : std::string();
    auto s = sessions_.GetSession(sid);
    if (!s) return ErrJson("unknown debug session: " + sid);

    std::string func = args.find("func") ? args.find("func")->AsString() : std::string();
    if (func.empty())
        return ErrJson("func must not be empty");

    bool paused_dbgp = false;
    {
        std::lock_guard<std::mutex> lock(s->mu);
        paused_dbgp = (s->state == "paused") && s->dbgp && s->dbgp->IsConnected();
    }

    json::Value cmd = json::Value::Object();
    cmd.Set("cmd", json::Value::String("call"));
    cmd.Set("func", json::Value::String(func));
    if (const json::Value *av = args.find("args"))
        cmd.Set("args", *av);
    cmd.Set("defer", json::Value::Bool(paused_dbgp));

    json::Value reply;
    if (!s->PayloadRpc(cmd, reply, 5000))
        return ErrJson("payload did not answer call");

    if (paused_dbgp && reply.find("deferred") && reply.find("deferred")->AsBool(false))
    {
        int64_t ticket = reply.find("ticket") ? reply.find("ticket")->AsInt64(0) : 0;
        XmlNode st_resp;
        s->dbgp->Command("status", st_resp, 4000);
        json::Value col = json::Value::Object();
        col.Set("cmd", json::Value::String("safepoint_collect"));
        col.Set("ticket", json::Value::Int(ticket));
        if (!s->PayloadRpc(col, reply, 5000))
            return ErrJson("payload did not answer safepoint_collect for call");
    }
    return reply;
}

json::Value ToolRegistry::ToolWatchpointSet(const json::Value &args)
{
    std::string sid = args.find("session_id") ? args.find("session_id")->AsString() : std::string();
    auto s = sessions_.GetSession(sid);
    if (!s) return ErrJson("unknown debug session: " + sid);

    json::Value cmd = json::Value::Object();
    cmd.Set("cmd", json::Value::String("watchpoint_set"));
    if (const json::Value *v = args.find("var")) cmd.Set("var", *v);
    if (const json::Value *v = args.find("address")) cmd.Set("address", *v);
    if (const json::Value *v = args.find("size")) cmd.Set("size", *v);
    if (const json::Value *v = args.find("mode")) cmd.Set("mode", *v);

    json::Value reply;
    if (!s->PayloadRpc(cmd, reply, 5000))
        return ErrJson("payload did not answer watchpoint_set");
    return reply;
}

json::Value ToolRegistry::ToolWatchpointRemove(const json::Value &args)
{
    std::string sid = args.find("session_id") ? args.find("session_id")->AsString() : std::string();
    auto s = sessions_.GetSession(sid);
    if (!s) return ErrJson("unknown debug session: " + sid);

    json::Value cmd = json::Value::Object();
    cmd.Set("cmd", json::Value::String("watchpoint_remove"));
    if (const json::Value *v = args.find("slot")) cmd.Set("slot", *v);

    json::Value reply;
    if (!s->PayloadRpc(cmd, reply, 5000))
        return ErrJson("payload did not answer watchpoint_remove");
    return reply;
}

json::Value ToolRegistry::ToolDiffTrace(const json::Value &args)
{
    std::string ia = args.find("interp_a") ? args.find("interp_a")->AsString() : std::string();
    std::string ib = args.find("interp_b") ? args.find("interp_b")->AsString() : std::string();

    std::string rust_da, rust_db;
    bool a_is_rust = RustAhkClient::ParseRustOracleName(ia, rust_da);
    bool b_is_rust = RustAhkClient::ParseRustOracleName(ib, rust_db);

    Oracle oa, ob;
    std::string err;
    if (!a_is_rust && !router_.Resolve(ia, oa, err)) return ErrJson(err);
    if (!b_is_rust && !router_.Resolve(ib, ob, err)) return ErrJson(err);
    if ((a_is_rust || b_is_rust) && !rust_ahk_)
        return ErrJson("RustAhkClient not initialized");

    OneShotRequest req;
    req.is_check = false;
    req.trace = true;
    if (const json::Value *v = args.find("source")) req.source = v->AsString();
    if (const json::Value *v = args.find("file")) req.file = v->AsString();
    if (const json::Value *av = args.find("args"))
    {
        if (av->IsArray())
            for (const auto &it : av->items)
                if (it.IsString()) req.args.push_back(it.AsString());
    }
    if (const json::Value *v = args.find("timeout_ms"))
        req.timeout_ms = (DWORD)v->AsInt64(15000);
    else
        req.timeout_ms = 15000;
    if (const json::Value *v = args.find("trace_capacity"))
        req.trace_capacity = (uint32_t)v->AsInt64(0);
    req.win32_categories_mask = ParseWin32MaskArg(args.find("win32_categories"));

    std::string inline_src = req.source;
    if ((a_is_rust || b_is_rust) && inline_src.empty() && !req.file.empty() &&
        !ReadFileUtf8ForInline(req.file, inline_src))
    {
        return ErrJson("could not read file for Rust ahk diff: " + req.file);
    }

    auto run_rust_side = [&](const std::string &name, const std::string &dialect, json::Value &out_trace) {
        json::Value r = rust_ahk_->Run(inline_src, dialect, req.args, true, req.trace_capacity);
        json::Value s = json::Value::Object();
        s.Set("interpreter", json::Value::String(name));
        bool ok = r.find("ok") ? r.find("ok")->AsBool(false) : false;
        s.Set("started", json::Value::Bool(true));
        s.Set("ok", json::Value::Bool(ok));
        s.Set("output", json::Value::String(r.find("output") ? r.find("output")->AsString() : std::string()));
        s.Set("died", json::Value::Bool(false));
        s.Set("hung", json::Value::Bool(false));
        if (const json::Value *ev = r.find("error"))
        {
            if (ev->IsString() && !ev->AsString().empty())
                s.Set("error", *ev);
        }
        if (const json::Value *tr = r.find("trace"))
        {
            out_trace = *tr;
            if (const json::Value *evs = tr->find("events"))
                s.Set("eventCount", json::Value::Int((int64_t)evs->items.size()));
        }
        if (const json::Value *pr = r.find("profile"))
        {
            if (const json::Value *te = pr->find("totalLineExecutions"))
                s.Set("totalLineExecutions", *te);
        }
        if (const json::Value *st = r.find("steps"))
            s.Set("steps", *st);
        return s;
    };

    auto summarize_vanilla = [](const Oracle &o, const OneShotResult &r) {
        json::Value s = json::Value::Object();
        s.Set("interpreter", json::Value::String(o.name));
        s.Set("started", json::Value::Bool(r.started));
        s.Set("ok", json::Value::Bool(r.started && !r.died && !r.hung && r.errors.empty()));
        s.Set("output", json::Value::String(r.output));
        s.Set("exitCode", json::Value::Int((int64_t)(int)r.exit_code));
        s.Set("died", json::Value::Bool(r.died));
        s.Set("hung", json::Value::Bool(r.hung));
        if (!r.errors.empty()) s.Set("error", json::Value::String(r.errors[0]));
        if (const json::Value *evs = r.trace.find("events"))
            s.Set("eventCount", json::Value::Int((int64_t)evs->items.size()));
        if (const json::Value *te = r.profile.find("totalLineExecutions"))
            s.Set("totalLineExecutions", *te);
        return s;
    };

    auto extract_line_events = [](const json::Value &trace_obj) {
        std::vector<json::Value> lines;
        if (const json::Value *evs = trace_obj.find("events"))
        {
            if (evs->IsArray())
            {
                for (const auto &ev : evs->items)
                {
                    const json::Value *kv = ev.find("kind");
                    if (!kv || kv->AsString() == "line")
                        lines.push_back(ev);
                }
            }
        }
        return lines;
    };

    if (a_is_rust || b_is_rust)
    {
        json::Value tr_a = json::Value::Null();
        json::Value tr_b = json::Value::Null();
        json::Value sa, sb;
        if (a_is_rust)
        {
            sa = run_rust_side(ia, rust_da, tr_a);
        }
        else
        {
            OneShotResult ra = sessions_.RunOneShot(oa, req);
            tr_a = ra.trace;
            sa = summarize_vanilla(oa, ra);
        }
        if (b_is_rust)
        {
            sb = run_rust_side(ib, rust_db, tr_b);
        }
        else
        {
            OneShotResult rb = sessions_.RunOneShot(ob, req);
            tr_b = rb.trace;
            sb = summarize_vanilla(ob, rb);
        }

        std::vector<json::Value> la_evs = extract_line_events(tr_a);
        std::vector<json::Value> lb_evs = extract_line_events(tr_b);
        size_t na = la_evs.size(), nb = lb_evs.size();
        size_t nmin = na < nb ? na : nb;
        bool trace_div = false;
        size_t div_idx = 0;
        json::Value step_a = json::Value::Null();
        json::Value step_b = json::Value::Null();
        if (na > 0 && nb > 0)
        {
            for (size_t i = 0; i < nmin; ++i)
            {
                int64_t la = la_evs[i].find("line") ? la_evs[i].find("line")->AsInt64(0) : 0;
                int64_t lb = lb_evs[i].find("line") ? lb_evs[i].find("line")->AsInt64(0) : 0;
                if (la != lb)
                {
                    trace_div = true;
                    div_idx = i;
                    step_a = la_evs[i];
                    step_b = lb_evs[i];
                    break;
                }
            }
            if (!trace_div && na != nb)
            {
                trace_div = true;
                div_idx = nmin;
                if (nmin < na) step_a = la_evs[nmin];
                if (nmin < nb) step_b = lb_evs[nmin];
            }
        }

        bool eq_out = (sa.find("output")->AsString() == sb.find("output")->AsString());
        std::string ea = sa.find("error") ? sa.find("error")->AsString() : std::string();
        std::string eb = sb.find("error") ? sb.find("error")->AsString() : std::string();
        bool eq_exit = ((sa.find("ok")->AsBool(false) == sb.find("ok")->AsBool(false)) &&
                        (ea.empty() == eb.empty()));
        json::Value div = json::Value::Object();
        div.Set("diverged", json::Value::Bool(trace_div || !eq_out || !eq_exit));
        div.Set("traceDiverged", json::Value::Bool(trace_div));
        div.Set("index", json::Value::Int((int64_t)div_idx));
        if (trace_div)
            div.Set("firstDivergentEventIndex", json::Value::Int((int64_t)div_idx));
        if (!step_a.IsNull()) div.Set("stepA", step_a);
        if (!step_b.IsNull()) div.Set("stepB", step_b);

        json::Value out = json::Value::Object();
        out.Set("ok", json::Value::Bool(true));
        out.Set("equivalentOutput", json::Value::Bool(eq_out));
        out.Set("equivalentOutcome", json::Value::Bool(eq_exit));
        out.Set("divergence", std::move(div));
        out.Set("sideA", std::move(sa));
        out.Set("sideB", std::move(sb));
        return out;
    }

    OneShotResult ra = sessions_.RunOneShot(oa, req);
    OneShotResult rb = sessions_.RunOneShot(ob, req);

    const json::Value *evs_a = ra.trace.find("events");
    const json::Value *evs_b = rb.trace.find("events");
    size_t na = (evs_a && evs_a->IsArray()) ? evs_a->items.size() : 0;
    size_t nb = (evs_b && evs_b->IsArray()) ? evs_b->items.size() : 0;
    size_t nmin = na < nb ? na : nb;

    bool diverged = false;
    size_t div_idx = 0;
    json::Value step_a = json::Value::Null();
    json::Value step_b = json::Value::Null();
    for (size_t i = 0; i < nmin; ++i)
    {
        const json::Value &ea = evs_a->items[i];
        const json::Value &eb = evs_b->items[i];
        int64_t la = ea.find("line") ? ea.find("line")->AsInt64(0) : 0;
        int64_t lb = eb.find("line") ? eb.find("line")->AsInt64(0) : 0;
        int64_t fa = ea.find("fileIndex") ? ea.find("fileIndex")->AsInt64(0) : 0;
        int64_t fb = eb.find("fileIndex") ? eb.find("fileIndex")->AsInt64(0) : 0;
        if (la != lb || fa != fb)
        {
            diverged = true;
            div_idx = i;
            step_a = ea;
            step_b = eb;
            break;
        }
    }
    if (!diverged && na != nb)
    {
        diverged = true;
        div_idx = nmin;
        if (nmin < na) step_a = evs_a->items[nmin];
        if (nmin < nb) step_b = evs_b->items[nmin];
    }

    bool eq_out = (ra.output == rb.output);
    bool eq_exit = (ra.exit_code == rb.exit_code && ra.died == rb.died && ra.errors == rb.errors);

    json::Value div = json::Value::Object();
    div.Set("diverged", json::Value::Bool(diverged || !eq_out || !eq_exit));
    div.Set("traceDiverged", json::Value::Bool(diverged));
    div.Set("index", json::Value::Int((int64_t)div_idx));
    if (!step_a.IsNull()) div.Set("stepA", step_a);
    if (!step_b.IsNull()) div.Set("stepB", step_b);

    json::Value out = json::Value::Object();
    out.Set("ok", json::Value::Bool(true));
    out.Set("equivalentOutput", json::Value::Bool(eq_out));
    out.Set("equivalentOutcome", json::Value::Bool(eq_exit));
    out.Set("divergence", std::move(div));
    out.Set("sideA", summarize_vanilla(oa, ra));
    out.Set("sideB", summarize_vanilla(ob, rb));
    return out;
}

json::Value ToolRegistry::ToolMemoryRead(const json::Value &args)
{
    std::string sid = args.find("session_id") ? args.find("session_id")->AsString() : std::string();
    auto s = sessions_.GetSession(sid);
    if (!s) return ErrJson("unknown debug session: " + sid);

    json::Value cmd = json::Value::Object();
    cmd.Set("cmd", json::Value::String("memory_read"));
    if (const json::Value *v = args.find("address")) cmd.Set("address", *v);
    if (const json::Value *v = args.find("size")) cmd.Set("size", *v);
    if (const json::Value *v = args.find("format")) cmd.Set("format", *v);
    json::Value reply;
    if (!s->PayloadRpc(cmd, reply, 5000))
        return ErrJson("payload did not answer memory_read");
    return reply;
}

json::Value ToolRegistry::ToolModulesList(const json::Value &args)
{
    std::string sid = args.find("session_id") ? args.find("session_id")->AsString() : std::string();
    auto s = sessions_.GetSession(sid);
    if (!s) return ErrJson("unknown debug session: " + sid);

    json::Value cmd = json::Value::Object();
    cmd.Set("cmd", json::Value::String("modules_list"));
    json::Value reply;
    if (!s->PayloadRpc(cmd, reply, 5000))
        return ErrJson("payload did not answer modules_list");
    return reply;
}

json::Value ToolRegistry::ToolRustAhkSurface(const json::Value &args)
{
    if (!rust_ahk_) return ErrJson("RustAhkClient not initialized");
    std::string dialect = args.find("dialect") ? args.find("dialect")->AsString() : "v2";
    std::string name = args.find("name") ? args.find("name")->AsString() : std::string();
    return rust_ahk_->Surface(dialect, name);
}

json::Value ToolRegistry::ToolProbeMatrix(const json::Value &args)
{
    const json::Value *cv = args.find("cases");
    if (!cv || !cv->IsArray() || cv->items.empty())
        return ErrJson("cases must be a non-empty array");

    std::string mode = args.find("mode") ? args.find("mode")->AsString() : "check";
    if (mode != "check" && mode != "run")
        return ErrJson("mode must be 'check' or 'run'");

    std::vector<std::string> interps;
    if (const json::Value *iv = args.find("interpreters"))
    {
        if (iv->IsArray())
        {
            for (const auto &it : iv->items)
                if (it.IsString() && !it.AsString().empty())
                    interps.push_back(it.AsString());
        }
    }
    if (interps.empty())
    {
        for (const auto &o : router_.PrimaryAutoOrder())
            interps.push_back(o.name);
        if (rust_ahk_ && rust_ahk_->IsConfigured())
            interps.push_back("rust-v2.1");
    }
    if (interps.empty())
        return ErrJson("no interpreters configured for probe_matrix");

    uint32_t w32_mask = ParseWin32MaskArg(args.find("win32_categories"));
    bool trace = (args.find("trace") && args.find("trace")->AsBool(false)) || (w32_mask != 0);
    DWORD timeout_ms = (args.find("timeout_ms") && args.find("timeout_ms")->IsNumber() &&
                        args.find("timeout_ms")->AsInt64(0) > 0)
                           ? (DWORD)args.find("timeout_ms")->AsInt64(15000)
                           : 15000;

    json::Value results = json::Value::Array();
    int64_t diverged_count = 0;

    for (size_t ci = 0; ci < cv->items.size(); ++ci)
    {
        const json::Value &cobj = cv->items[ci];
        std::string cname = cobj.find("name") ? cobj.find("name")->AsString() : ("case-" + std::to_string(ci + 1));
        std::string csrc = cobj.find("source") ? cobj.find("source")->AsString() : std::string();
        std::vector<std::string> cargs;
        if (const json::Value *av = cobj.find("args"))
        {
            if (av->IsArray())
                for (const auto &it : av->items)
                    if (it.IsString()) cargs.push_back(it.AsString());
        }

        json::Value outcomes = json::Value::Object();
        bool have_baseline = false;
        bool base_ok = false;
        std::string base_out;
        bool case_diverged = false;

        for (const std::string &interp : interps)
        {
            json::Value item;
            std::string rust_dialect;
            if (RustAhkClient::ParseRustOracleName(interp, rust_dialect))
            {
                if (!rust_ahk_)
                    item = ErrJson("RustAhkClient not initialized");
                else if (mode == "check")
                    item = rust_ahk_->Check(csrc, rust_dialect);
                else
                    item = rust_ahk_->Run(csrc, rust_dialect, cargs, trace);
            }
            else
            {
                Oracle o;
                std::string rerr;
                if (!router_.Resolve(interp, o, rerr))
                {
                    item = ErrJson(rerr);
                }
                else
                {
                    OneShotRequest req;
                    req.is_check = (mode == "check");
                    req.source = csrc;
                    req.args = cargs;
                    req.timeout_ms = timeout_ms;
                    req.trace = (!req.is_check && trace);
                    req.win32_categories_mask = (!req.is_check) ? w32_mask : 0;
                    OneShotResult r = sessions_.RunOneShot(o, req);
                    if (req.is_check)
                    {
                        item = FormatCheckJson(r, interp);
                    }
                    else
                    {
                        item = json::Value::Object();
                        bool ok = r.started && !r.died && !r.hung && r.errors.empty();
                        item.Set("ok", json::Value::Bool(ok));
                        item.Set("output", json::Value::String(r.output));
                        item.Set("code", json::Value::Int((int64_t)(int)r.exit_code));
                        item.Set("died", json::Value::Bool(r.died));
                        item.Set("hung", json::Value::Bool(r.hung));
                        if (!r.errors.empty())
                            item.Set("error", json::Value::String(r.errors[0]));
                        if (!r.dialogs.empty())
                        {
                            json::Value dlgs = json::Value::Array();
                            dlgs.items = r.dialogs;
                            item.Set("dialogs", std::move(dlgs));
                        }
                        if (!r.trace.IsNull())
                        {
                            json::Value w32_arr = json::Value::Array();
                            if (const json::Value *evs = r.trace.find("events"))
                            {
                                for (const auto &ev : evs->items)
                                {
                                    const json::Value *kd = ev.find("kind");
                                    if (kd && kd->AsString() == "win32")
                                        w32_arr.Push(ev);
                                }
                            }
                            if (!w32_arr.items.empty())
                                item.Set("win32Calls", std::move(w32_arr));
                        }
                    }
                }
            }

            bool this_ok = item.find("ok") ? item.find("ok")->AsBool(false) : false;
            std::string this_out = item.find("output") ? item.find("output")->AsString() : std::string();
            if (!have_baseline)
            {
                have_baseline = true;
                base_ok = this_ok;
                base_out = this_out;
            }
            else if (this_ok != base_ok || (mode == "run" && this_out != base_out))
            {
                case_diverged = true;
            }
            outcomes.Set(interp, std::move(item));
        }

        if (case_diverged)
            diverged_count++;
        json::Value row = json::Value::Object();
        row.Set("name", json::Value::String(cname));
        row.Set("diverged", json::Value::Bool(case_diverged));
        row.Set("outcomes", std::move(outcomes));
        results.Push(std::move(row));
    }

    json::Value interps_arr = json::Value::Array();
    for (const auto &n : interps)
        interps_arr.Push(json::Value::String(n));

    json::Value out = json::Value::Object();
    out.Set("ok", json::Value::Bool(true));
    out.Set("mode", json::Value::String(mode));
    out.Set("interpreters", std::move(interps_arr));
    out.Set("totalCases", json::Value::Int((int64_t)cv->items.size()));
    out.Set("divergedCases", json::Value::Int(diverged_count));
    out.Set("results", std::move(results));
    return out;
}

static uint64_t ParseBaseArg(const json::Value *v)
{
    if (!v) return 0;
    if (v->IsNumber()) return (uint64_t)v->AsInt64(0);
    if (v->IsString()) return (uint64_t)strtoull(v->AsString().c_str(), nullptr, 0);
    return 0;
}

json::Value ToolRegistry::ToolGhydraStatus(const json::Value &args)
{
    if (!ghydra_) return ErrJson("GhydraClient not initialized");
    bool rescan = args.find("rescan") ? args.find("rescan")->AsBool(false) : false;
    return ghydra_->Status(rescan);
}

json::Value ToolRegistry::ToolGhydraDecompile(const json::Value &args)
{
    if (!ghydra_) return ErrJson("GhydraClient not initialized");
    std::string target = args.find("target") ? args.find("target")->AsString() : std::string();
    if (target.empty()) return ErrJson("target must not be empty");
    uint64_t rbase = ParseBaseArg(args.find("runtime_base"));
    return ghydra_->Decompile(target, rbase);
}

json::Value ToolRegistry::ToolGhydraXrefs(const json::Value &args)
{
    if (!ghydra_) return ErrJson("GhydraClient not initialized");
    std::string target = args.find("target") ? args.find("target")->AsString() : std::string();
    if (target.empty()) return ErrJson("target must not be empty");
    uint64_t rbase = ParseBaseArg(args.find("runtime_base"));
    std::string dir = args.find("direction") ? args.find("direction")->AsString() : "to";
    return ghydra_->Xrefs(target, rbase, dir);
}

json::Value ToolRegistry::ToolGhydraSyncCrash(const json::Value &args)
{
    if (!ghydra_) return ErrJson("GhydraClient not initialized");
    json::Value rep;
    if (const json::Value *cr = args.find("crash_report"))
    {
        if (cr->IsObject()) rep = *cr;
    }
    if (rep.IsNull())
    {
        std::string sid = args.find("session_id") ? args.find("session_id")->AsString() : std::string();
        if (!sid.empty())
        {
            if (auto s = sessions_.GetSession(sid))
            {
                std::lock_guard<std::mutex> lock(s->mu);
                rep = s->crash_report;
            }
        }
    }
    if (!rep.IsObject())
        return ErrJson("provide crash_report object or crashed session_id");
    return ghydra_->SyncCrash(rep);
}

json::Value ToolRegistry::ToolGhydraDiscoverProfile(const json::Value &args)
{
    if (!ghydra_) return ErrJson("GhydraClient not initialized");
    std::string oracle = args.find("oracle") ? args.find("oracle")->AsString() : std::string();
    return ghydra_->DiscoverProfile(oracle);
}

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

json::Value ToolRegistry::DispatchAnyTool(const std::string &name, const json::Value &args, DWORD timeout_ms)
{
    if (name.empty())
        return ErrJson("tool name cannot be empty");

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
        return FormatUpstreamCallResult(pfx, orig, raw);
    }

    if (timeout_ms > 0 && name == "run" && (!args.IsObject() || !args.find("timeout_ms")))
    {
        json::Value adj = args.IsObject() ? args : json::Value::Object();
        adj.Set("timeout_ms", json::Value::Int((int64_t)timeout_ms));
        return CallTool(name, adj);
    }

    return CallTool(name, args);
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

json::Value ToolRegistry::CallTool(const std::string &name, const json::Value &args)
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
    if (name == "symbols_list") return ToolSymbolsList(args);
    if (name == "runtime_inspect") return ToolRuntimeInspect(args);
    if (name == "gui_render") return ToolGuiRender(args);
    if (name == "eval") return ToolEval(args);
    if (name == "call") return ToolCall(args);
    if (name == "watchpoint_set") return ToolWatchpointSet(args);
    if (name == "watchpoint_remove") return ToolWatchpointRemove(args);
    if (name == "diff_trace") return ToolDiffTrace(args);
    if (name == "memory_read") return ToolMemoryRead(args);
    if (name == "modules_list") return ToolModulesList(args);
    if (name == "rust_ahk_surface") return ToolRustAhkSurface(args);
    if (name == "probe_matrix") return ToolProbeMatrix(args);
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
