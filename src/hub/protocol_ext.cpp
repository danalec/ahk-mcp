// SPDX-License-Identifier: Apache-2.0
// MCP protocol extensions implementation. See protocol_ext.h.

#include "protocol_ext.h"
#include "tools.h"
#include "../common/encoding.h"

#include <windows.h>
#include <bcrypt.h>

#include <algorithm>
#include <chrono>
#include <condition_variable>
#include <cstdio>
#include <map>
#include <mutex>
#include <set>
#include <string>
#include <thread>
#include <vector>

namespace hub {
namespace {

json::Value Err(const std::string &msg, int code = -32602)
{
    json::Value o = json::Value::Object();
    json::Value e = json::Value::Object();
    e.Set("code", json::Value::Int(code));
    e.Set("message", json::Value::String(msg));
    o.Set("error", std::move(e));
    return o;
}

std::string NowIso8601()
{
    SYSTEMTIME st;
    GetSystemTime(&st);
    char buf[40];
    snprintf(buf, sizeof(buf), "%04u-%02u-%02uT%02u:%02u:%02uZ",
             (unsigned)st.wYear, (unsigned)st.wMonth, (unsigned)st.wDay,
             (unsigned)st.wHour, (unsigned)st.wMinute, (unsigned)st.wSecond);
    return std::string(buf);
}

int64_t NowMs()
{
    return std::chrono::duration_cast<std::chrono::milliseconds>(
               std::chrono::system_clock::now().time_since_epoch())
        .count();
}

std::string RandomTaskId()
{
    unsigned char bytes[16];
    if (BCryptGenRandom(nullptr, bytes, sizeof(bytes), BCRYPT_USE_SYSTEM_PREFERRED_RNG) != 0)
    {
        // Fallback (still high-entropy enough for a local single-user server).
        for (auto &b : bytes) b = (unsigned char)(rand() & 0xFF);
    }
    static const char *hex = "0123456789abcdef";
    std::string out;
    for (unsigned char b : bytes)
    {
        out += hex[b >> 4];
        out += hex[b & 0xF];
    }
    return out;
}

bool InSet(const std::set<std::string> &s, const std::string &n)
{
    return s.find(n) != s.end();
}

const std::set<std::string> &MutatingTools()
{
    static const std::set<std::string> s = {
        "run", "debug_launch", "debug_terminate", "debug_continue", "debug_pause",
        "debug_step", "debug_attach", "debug_detach", "breakpoint_set",
        "breakpoint_remove", "breakpoint_update", "var_set", "trace_control",
        "watchpoint_set", "watchpoint_remove", "eval", "call", "gui_render",
        "key_history", "oracle_config", "upstream_config", "upstream_call",
        "pipeline_run", "tool_call", "diff_trace", "probe_matrix"};
    return s;
}

const std::set<std::string> &DestructiveTools()
{
    static const std::set<std::string> s = {
        "var_set", "breakpoint_remove", "watchpoint_remove", "debug_terminate",
        "key_history", "oracle_config", "upstream_config"};
    return s;
}

const std::set<std::string> &OpenWorldTools()
{
    static const std::set<std::string> s = {
        "run", "debug_launch", "debug_attach", "eval", "call", "upstream_call",
        "tool_call", "pipeline_run", "diff_trace", "probe_matrix", "navigate",
        "uia_windows", "uia_tree", "uia_find", "uia_element", "uia_under_cursor",
        "uia_highlight"};
    return s;
}

const std::set<std::string> &TaskCapableTools()
{
    static const std::set<std::string> s = {
        "run", "probe_matrix", "diff_trace", "pipeline_run", "debug_launch",
        "trace_export", "navigate", "uia_tree", "uia_find", "tool_call"};
    return s;
}

json::Value Prop(const char *type)
{
    json::Value o = json::Value::Object();
    o.Set("type", json::Value::String(type));
    return o;
}

// Meaningful output schemas for a curated set of structured tools. No strict
// `required` so both success ({ok:true,...}) and error ({ok:false,error})
// results conform.
json::Value BuildOutputSchema(const std::string &name)
{
    json::Value props = json::Value::Object();
    props.Set("ok", Prop("boolean"));
    props.Set("error", Prop("string"));
    if (name == "uia_windows")
    {
        json::Value win = json::Value::Object();
        win.Set("type", json::Value::String("array"));
        props.Set("windows", std::move(win));
    }
    else if (name == "uia_tree")
    {
        props.Set("hwnd", Prop("integer"));
        json::Value lines = json::Value::Object();
        lines.Set("type", json::Value::String("array"));
        props.Set("lines", std::move(lines));
        props.Set("meta", Prop("object"));
    }
    else if (name == "uia_find")
    {
        json::Value m = json::Value::Object();
        m.Set("type", json::Value::String("array"));
        props.Set("matches", std::move(m));
        props.Set("scanned", Prop("integer"));
    }
    else if (name == "uia_element")
    {
        props.Set("controlType", Prop("string"));
        props.Set("controlTypeId", Prop("integer"));
        props.Set("name", Prop("string"));
        props.Set("automationId", Prop("string"));
        props.Set("className", Prop("string"));
        props.Set("enabled", Prop("boolean"));
        props.Set("offscreen", Prop("boolean"));
        props.Set("path", Prop("string"));
        props.Set("rect", Prop("object"));
        json::Value pats = json::Value::Object();
        pats.Set("type", json::Value::String("array"));
        props.Set("patterns", std::move(pats));
        props.Set("snippet", Prop("string"));
        props.Set("snippetValidated", Prop("boolean"));
    }
    else if (name == "navigate")
    {
        props.Set("engine", Prop("string"));
        props.Set("approximate", Prop("boolean"));
        json::Value syms = json::Value::Object();
        syms.Set("type", json::Value::String("array"));
        props.Set("symbols", std::move(syms));
        json::Value locs = json::Value::Object();
        locs.Set("type", json::Value::String("array"));
        props.Set("locations", std::move(locs));
        props.Set("contents", Prop("string"));
        json::Value ch = json::Value::Object();
        ch.Set("type", json::Value::String("array"));
        props.Set("changes", std::move(ch));
        props.Set("applied", Prop("boolean"));
    }
    else if (name == "check")
    {
        props.Set("interpreter", Prop("string"));
        props.Set("line", Prop("integer"));
        props.Set("column", Prop("integer"));
        json::Value w = json::Value::Object();
        w.Set("type", json::Value::String("array"));
        props.Set("warnings", std::move(w));
    }
    else if (name == "debug_sessions")
    {
        json::Value s = json::Value::Object();
        s.Set("type", json::Value::String("array"));
        props.Set("sessions", std::move(s));
    }
    else
    {
        return json::Value::Null();
    }
    json::Value schema = json::Value::Object();
    schema.Set("type", json::Value::String("object"));
    schema.Set("properties", std::move(props));
    return schema;
}

std::string HumanizeTitle(const std::string &name)
{
    std::string out;
    bool cap = true;
    for (char c : name)
    {
        if (c == '_') { out += ' '; cap = true; continue; }
        if (cap) { out += (char)toupper((unsigned char)c); cap = false; }
        else out += c;
    }
    return out;
}

// Static AHK v2 script templates exposed as resources.
struct Template { const char *slug; const char *name; const char *desc; const char *code; };
const Template kTemplates[] = {
    {"hotkey-toggle", "Hotkey Toggle", "Toggle a hotkey on/off with a tray tip.",
     "#Requires AutoHotkey v2.0\nenabled := true\n^!h:: {\n    global enabled\n    enabled := !enabled\n    TrayTip(enabled ? \"Hotkey ON\" : \"Hotkey OFF\", \"Toggle\")\n}\n"},
    {"clipboard-manager", "Clipboard Manager", "Append copied text to a log file.",
     "#Requires AutoHotkey v2.0\nOnClipboardChange(ClipChanged)\nClipChanged(type) {\n    if (type = 1)\n        FileAppend(A_Clipboard \"`n\", A_ScriptDir \"\\clipboard.log\")\n}\n"},
    {"file-watcher", "File System Watcher", "Watch a folder and report changes.",
     "#Requires AutoHotkey v2.0\nwatch := A_ScriptDir\nSetTimer(() => CheckFolder(watch), 1000)\nCheckFolder(dir) {\n    ; enumerate and react to changes here\n}\n"},
    {"cpu-monitor", "CPU Monitor", "Periodically sample a process CPU time.",
     "#Requires AutoHotkey v2.0\nSetTimer(SampleCpu, 2000)\nSampleCpu() {\n    ; use DllCall(\"GetProcessTimes\", ...) to sample\n}\n"},
};

} // namespace

// ---- tool metadata ----------------------------------------------------------

std::string ToolTitle(const std::string &name)
{
    return HumanizeTitle(name);
}

json::Value ToolAnnotations(const std::string &name)
{
    bool readOnly = !InSet(MutatingTools(), name);
    json::Value a = json::Value::Object();
    a.Set("title", json::Value::String(ToolTitle(name)));
    a.Set("readOnlyHint", json::Value::Bool(readOnly));
    a.Set("destructiveHint", json::Value::Bool(InSet(DestructiveTools(), name)));
    a.Set("idempotentHint", json::Value::Bool(readOnly));
    a.Set("openWorldHint", json::Value::Bool(InSet(OpenWorldTools(), name)));
    return a;
}

std::string ToolTaskSupport(const std::string &name)
{
    return InSet(TaskCapableTools(), name) ? "optional" : "forbidden";
}

bool ToolHasOutputSchema(const std::string &name)
{
    return !BuildOutputSchema(name).IsNull();
}

json::Value ToolOutputSchema(const std::string &name)
{
    return BuildOutputSchema(name);
}

// ---- prompts ----------------------------------------------------------------

namespace {
struct PromptDef { const char *name; const char *desc; const char *arg; const char *argdesc; const char *body; };
const PromptDef kPrompts[] = {
    {"debug-script", "Debug an AutoHotkey script step by step", "file", "Path to the .ahk script",
     "Debug the AutoHotkey script at '{file}'. Launch it under the debugger, set breakpoints where it fails, inspect variables and the call stack, and explain the root cause."},
    {"audit-hotkeys", "Audit hotkeys and hook conflicts", "file", "Optional script to scope the audit",
     "Audit the live hotkeys and keyboard hooks{file}. Use key_history to list hotkeys and hooks, detect conflicts, and report any binding collisions."},
    {"parity-check", "Compare interpreter behavior", "source", "AHK source to compare",
     "Run the following AutoHotkey source across two interpreters and report the first behavioral divergence:\n{source}"},
    {"write-uia-selector", "Write a verified UIA selector", "window", "Target window title",
     "Inspect the live UI Automation tree of the window '{window}' and produce a durable, verified selector for the control I describe. Use uia_windows, uia_tree, uia_find and uia_element."},
    {"explain-trace", "Explain a flight-recorder trace", "session", "Debug session id",
     "Read the execution timeline for session '{session}' and explain what the script did, highlighting Win32 calls, hotspots and any crash."},
};
} // namespace

json::Value PromptsList()
{
    json::Value arr = json::Value::Array();
    for (const auto &p : kPrompts)
    {
        json::Value o = json::Value::Object();
        o.Set("name", json::Value::String(p.name));
        o.Set("description", json::Value::String(p.desc));
        json::Value args = json::Value::Array();
        json::Value a = json::Value::Object();
        a.Set("name", json::Value::String(p.arg));
        a.Set("description", json::Value::String(p.argdesc));
        a.Set("required", json::Value::Bool(false));
        args.Push(std::move(a));
        o.Set("arguments", std::move(args));
        arr.Push(std::move(o));
    }
    json::Value out = json::Value::Object();
    out.Set("prompts", std::move(arr));
    return out;
}

json::Value PromptGet(const std::string &name, const json::Value &args)
{
    for (const auto &p : kPrompts)
    {
        if (name != p.name) continue;
        std::string body = p.body;
        std::string placeholder = std::string("{") + p.arg + "}";
        std::string val;
        if (args.IsObject())
        {
            const json::Value *av = args.find(p.arg);
            if (av && av->IsString()) val = av->AsString();
        }
        size_t pos;
        while ((pos = body.find(placeholder)) != std::string::npos)
            body.replace(pos, placeholder.size(), val);
        json::Value msg = json::Value::Object();
        msg.Set("role", json::Value::String("user"));
        json::Value content = json::Value::Object();
        content.Set("type", json::Value::String("text"));
        content.Set("text", json::Value::String(body));
        msg.Set("content", std::move(content));
        json::Value messages = json::Value::Array();
        messages.Push(std::move(msg));
        json::Value out = json::Value::Object();
        out.Set("description", json::Value::String(p.desc));
        out.Set("messages", std::move(messages));
        return out;
    }
    return Err("unknown prompt: " + name);
}

// ---- resources --------------------------------------------------------------

json::Value ResourcesList(ToolRegistry &registry)
{
    (void)registry;
    json::Value arr = json::Value::Array();
    auto add = [&arr](const char *uri, const char *name, const char *desc, const char *mime) {
        json::Value o = json::Value::Object();
        o.Set("uri", json::Value::String(uri));
        o.Set("name", json::Value::String(name));
        o.Set("description", json::Value::String(desc));
        o.Set("mimeType", json::Value::String(mime));
        arr.Push(std::move(o));
    };
    add("ahk://system/info", "System / Oracle Info", "Version, architecture and oracle capabilities.", "application/json");
    add("ahk://oracles", "Oracles", "Configured AutoHotkey oracles and checksums.", "application/json");
    add("ahk://sessions", "Debug Sessions", "Active and completed debug sessions.", "application/json");
    add("ahk://tools", "Tool Catalog", "All built-in tool schemas.", "application/json");
    add("ahk://docs/functions", "AHK Functions", "Built-in functions (runtime-fetched corpus).", "application/json");
    add("ahk://docs/variables", "AHK Variables", "Built-in variables (runtime-fetched corpus).", "application/json");
    add("ahk://docs/classes", "AHK Classes", "Built-in classes (runtime-fetched corpus).", "application/json");
    add("ahk://docs/methods", "AHK Methods", "Built-in methods (runtime-fetched corpus).", "application/json");
    add("ui://ahk/inspector", "ahk-mcp Inspector App", "MCP App HTML surface (io.modelcontextprotocol/ui).", "text/html;profile=mcp-app");
    for (const auto &t : kTemplates)
    {
        std::string uri = std::string("ahk://templates/") + t.slug;
        add(uri.c_str(), t.name, t.desc, "text/x-autohotkey");
    }
    json::Value out = json::Value::Object();
    out.Set("resources", std::move(arr));
    return out;
}

json::Value ResourceTemplates()
{
    json::Value arr = json::Value::Array();
    json::Value o = json::Value::Object();
    o.Set("uriTemplate", json::Value::String("ahk://session/{sessionId}/timeline"));
    o.Set("name", json::Value::String("Session Timeline"));
    o.Set("description", json::Value::String("Time-travel timeline for a debug session."));
    o.Set("mimeType", json::Value::String("application/json"));
    arr.Push(std::move(o));
    json::Value out = json::Value::Object();
    out.Set("resourceTemplates", std::move(arr));
    return out;
}

bool ResourceExists(const std::string &uri, ToolRegistry &registry)
{
    (void)registry;
    if (uri == "ahk://system/info" || uri == "ahk://oracles" ||
        uri == "ahk://sessions" || uri == "ahk://tools")
        return true;
    if (uri == "ahk://docs/functions" || uri == "ahk://docs/variables" ||
        uri == "ahk://docs/classes" || uri == "ahk://docs/methods")
        return true;
    if (uri == "ui://ahk/inspector")
        return true;
    if (uri.rfind("ahk://templates/", 0) == 0)
    {
        std::string slug = uri.substr(16);
        for (const auto &t : kTemplates)
            if (slug == t.slug) return true;
        return false;
    }
    if (uri.rfind("ahk://session/", 0) == 0 &&
        uri.size() > 9 && uri.substr(uri.size() - 9) == "/timeline")
        return true;
    return false;
}

json::Value ResourceRead(const std::string &uri, ToolRegistry &registry)
{
    std::string text;
    std::string mime = "application/json";
    if (uri == "ui://ahk/inspector")
    {
        mime = "text/html;profile=mcp-app";
        text =
            "<!doctype html><html lang=\"en\"><head><meta charset=\"utf-8\">"
            "<meta name=\"viewport\" content=\"width=device-width,initial-scale=1\">"
            "<title>ahk-mcp Inspector</title><style>body{font-family:system-ui,sans-serif;"
            "margin:0;padding:16px;background:#0b0e14;color:#e6e6e6}h1{font-size:1.1rem}"
            ".card{border:1px solid #2a2f3a;border-radius:10px;padding:12px;margin:8px 0}"
            "code{color:#f08724}</style></head><body><h1>ahk-mcp Live Inspector</h1>"
            "<div class=\"card\">MCP App surface. Use the embedded Live Inspector Web UI "
            "(<code>--ui</code>) for the full interactive debugger, or call "
            "<code>analytics</code> / <code>debug_sessions</code> for live state.</div>"
            "<div class=\"card\">Tools: 64 built-ins. See <code>ahk://tools</code>.</div>"
            "</body></html>";
    }
    else if (uri.rfind("ahk://templates/", 0) == 0)
    {
        std::string slug = uri.substr(16);
        for (const auto &t : kTemplates)
            if (slug == t.slug) { text = t.code; mime = "text/x-autohotkey"; break; }
        if (text.empty()) return Err("unknown resource: " + uri);
    }
    else
    {
        std::string tool;
        json::Value args = json::Value::Object();
        if (uri == "ahk://system/info") tool = "version";
        else if (uri == "ahk://oracles") { tool = "oracle_config"; args.Set("action", json::Value::String("get")); }
        else if (uri == "ahk://sessions") tool = "debug_sessions";
        else if (uri == "ahk://tools")
        {
            text = json::Dump(registry.AllToolsList());
        }
        else if (uri.rfind("ahk://docs/", 0) == 0)
        {
            std::string slug = uri.substr(11);
            std::string kind;
            if (slug == "functions") kind = "Function";
            else if (slug == "variables") kind = "Variable";
            else if (slug == "classes") kind = "Class";
            else if (slug == "methods") kind = "Method";
            else return Err("unknown resource: " + uri);
            text = json::Dump(registry.DocsResource(kind));
        }
        else if (uri.rfind("ahk://session/", 0) == 0 &&
                 uri.size() > 9 && uri.substr(uri.size() - 9) == "/timeline")
        {
            std::string id = uri.substr(14, uri.size() - 14 - 9);
            tool = "timeline_read";
            args.Set("session_id", json::Value::String(id));
        }
        else return Err("unknown resource: " + uri);
        if (text.empty())
            text = json::Dump(registry.CallTool(tool, args));
    }
    json::Value content = json::Value::Object();
    content.Set("uri", json::Value::String(uri));
    content.Set("mimeType", json::Value::String(mime));
    content.Set("text", json::Value::String(text));
    json::Value contents = json::Value::Array();
    contents.Push(std::move(content));
    json::Value out = json::Value::Object();
    out.Set("contents", std::move(contents));
    return out;
}

// ---- completion -------------------------------------------------------------

json::Value Complete(const json::Value &ref, const json::Value &argument,
                     ToolRegistry &registry)
{
    std::string value;
    std::string argname;
    if (argument.IsObject())
    {
        const json::Value *v = argument.find("value");
        const json::Value *n = argument.find("name");
        if (v && v->IsString()) value = v->AsString();
        if (n && n->IsString()) argname = n->AsString();
    }
    std::string low = enc::ToLowerAscii(value);
    std::vector<std::string> candidates;

    std::string reftype;
    if (ref.IsObject())
    {
        const json::Value *t = ref.find("type");
        if (t && t->IsString()) reftype = t->AsString();
    }

    if (reftype == "ref/tool")
    {
        if (argname == "interpreter")
            candidates = {"auto", "v1", "v2", "v2.1", "h-v1", "h-v2", "rust-v2.1"};
        else if (argname == "session_id")
        {
            json::Value s = registry.CallTool("debug_sessions", json::Value::Object());
            if (const json::Value *arr = s.find("sessions"))
                if (arr->IsArray())
                    for (const auto &it : arr->items)
                    {
                        const json::Value *id = it.find("session_id");
                        if (id && id->IsString()) candidates.push_back(id->AsString());
                    }
        }
        else
        {
            json::Value tl = registry.AllToolsList();
            if (const json::Value *arr = tl.find("tools"))
                if (arr->IsArray())
                    for (const auto &it : arr->items)
                    {
                        const json::Value *n = it.find("name");
                        if (n && n->IsString()) candidates.push_back(n->AsString());
                    }
        }
    }
    else if (reftype == "ref/resource")
    {
        json::Value rl = ResourcesList(registry);
        if (const json::Value *arr = rl.find("resources"))
            if (arr->IsArray())
                for (const auto &it : arr->items)
                {
                    const json::Value *u = it.find("uri");
                    if (u && u->IsString()) candidates.push_back(u->AsString());
                }
    }
    else if (reftype == "ref/prompt")
    {
        for (const auto &p : kPrompts) candidates.push_back(p.name);
    }

    json::Value values = json::Value::Array();
    int total = 0;
    for (const auto &c : candidates)
    {
        if (!low.empty() && enc::ToLowerAscii(c).find(low) == std::string::npos) continue;
        ++total;
        if (values.items.size() < 100) values.Push(json::Value::String(c));
    }
    json::Value completion = json::Value::Object();
    completion.Set("values", std::move(values));
    completion.Set("total", json::Value::Int(total));
    completion.Set("hasMore", json::Value::Bool(total > 100));
    json::Value out = json::Value::Object();
    out.Set("completion", std::move(completion));
    return out;
}

// ---- tasks ------------------------------------------------------------------

struct TaskManager::Impl {
    struct Task {
        std::string id, status, statusMessage, createdAt, lastUpdatedAt, toolName;
        int64_t ttl = -1;            // -1 => null (unlimited)
        int64_t pollInterval = 1000;
        int64_t createdMs = 0;
        int seq = 0;
        json::Value result;
        bool hasResult = false;
        bool cancelled = false;
    };
    std::mutex mu;
    std::condition_variable cv;
    std::map<std::string, Task> tasks;
    int nextSeq = 1;
    int maxConcurrent = 8;
    int64_t defaultTtl = 600000;
    int64_t pollInterval = 1000;
    NotifyFn notify;
    bool stopping = false;

    bool Terminal(const std::string &s)
    {
        return s == "completed" || s == "failed" || s == "cancelled";
    }

    json::Value TaskJson(const Task &t)
    {
        json::Value o = json::Value::Object();
        o.Set("taskId", json::Value::String(t.id));
        o.Set("status", json::Value::String(t.status));
        if (!t.statusMessage.empty()) o.Set("statusMessage", json::Value::String(t.statusMessage));
        o.Set("createdAt", json::Value::String(t.createdAt));
        o.Set("lastUpdatedAt", json::Value::String(t.lastUpdatedAt));
        if (t.ttl < 0) o.Set("ttl", json::Value::Null());
        else o.Set("ttl", json::Value::Int(t.ttl));
        o.Set("pollInterval", json::Value::Int(t.pollInterval));
        return o;
    }

    void Prune()
    {
        int64_t now = NowMs();
        for (auto it = tasks.begin(); it != tasks.end();)
        {
            const Task &t = it->second;
            if (Terminal(t.status) && t.ttl >= 0 && now - t.createdMs > t.ttl)
                it = tasks.erase(it);
            else
                ++it;
        }
    }

    int CountWorking()
    {
        int n = 0;
        for (const auto &kv : tasks)
            if (kv.second.status == "working") ++n;
        return n;
    }
};

TaskManager::TaskManager() : impl_(std::make_shared<Impl>()) {}
TaskManager::~TaskManager() { if (impl_) impl_->stopping = true; impl_->cv.notify_all(); }

void TaskManager::SetNotifier(NotifyFn fn) { impl_->notify = std::move(fn); }
void TaskManager::SetLimits(int max_concurrent, int64_t default_ttl_ms, int64_t poll_interval_ms)
{
    impl_->maxConcurrent = max_concurrent > 0 ? max_concurrent : 8;
    impl_->defaultTtl = default_ttl_ms;
    impl_->pollInterval = poll_interval_ms > 0 ? poll_interval_ms : 1000;
}
void TaskManager::Stop() { impl_->stopping = true; impl_->cv.notify_all(); }

json::Value TaskManager::Create(const std::string &tool_name, int64_t ttl_ms, ExecuteFn exec)
{
    auto impl = impl_;
    std::lock_guard<std::mutex> lk(impl->mu);
    impl->Prune();
    if (impl->CountWorking() >= impl->maxConcurrent)
        return Err("too many concurrent tasks (limit " + std::to_string(impl->maxConcurrent) + ")", -32600);
    Impl::Task t;
    t.id = RandomTaskId();
    t.status = "working";
    t.statusMessage = "The operation is now in progress.";
    t.createdAt = t.lastUpdatedAt = NowIso8601();
    t.createdMs = NowMs();
    t.toolName = tool_name;
    t.seq = impl->nextSeq++;
    t.ttl = ttl_ms > 0 ? ttl_ms : impl->defaultTtl;
    t.pollInterval = impl->pollInterval;
    std::string id = t.id;
    impl->tasks[id] = t;
    json::Value created = impl->TaskJson(impl->tasks[id]);

    std::thread([impl, id, exec]() {
        json::Value res = exec();
        std::lock_guard<std::mutex> lk(impl->mu);
        auto it = impl->tasks.find(id);
        if (it == impl->tasks.end()) return;
        Impl::Task &task = it->second;
        if (!task.cancelled)
        {
            bool isErr = res.find("isError") && res.find("isError")->AsBool(false);
            task.status = isErr ? "failed" : "completed";
            task.statusMessage = isErr ? "Tool execution returned isError." : "Completed.";
            task.result = std::move(res);
            task.hasResult = true;
            task.lastUpdatedAt = NowIso8601();
        }
        json::Value tj = impl->TaskJson(task);
        impl->cv.notify_all();
        if (impl->notify) impl->notify(tj);
    }).detach();

    json::Value out = json::Value::Object();
    out.Set("task", std::move(created));
    return out;
}

json::Value TaskManager::Get(const std::string &task_id)
{
    std::lock_guard<std::mutex> lk(impl_->mu);
    impl_->Prune();
    auto it = impl_->tasks.find(task_id);
    if (it == impl_->tasks.end()) return Err("task not found: " + task_id);
    return impl_->TaskJson(it->second);
}

json::Value TaskManager::List(const std::string &cursor)
{
    std::lock_guard<std::mutex> lk(impl_->mu);
    impl_->Prune();
    int after = 0;
    if (!cursor.empty()) after = atoi(cursor.c_str());
    std::vector<Impl::Task *> ordered;
    for (auto &kv : impl_->tasks) ordered.push_back(&kv.second);
    std::sort(ordered.begin(), ordered.end(),
              [](Impl::Task *a, Impl::Task *b) { return a->seq < b->seq; });
    json::Value arr = json::Value::Array();
    int last = 0;
    int count = 0;
    for (auto *t : ordered)
    {
        if (t->seq <= after) continue;
        if (count >= 50) break;
        arr.Push(impl_->TaskJson(*t));
        last = t->seq;
        ++count;
    }
    json::Value out = json::Value::Object();
    out.Set("tasks", std::move(arr));
    bool more = false;
    for (auto *t : ordered) if (t->seq > last) { more = true; break; }
    if (more) out.Set("nextCursor", json::Value::String(std::to_string(last)));
    return out;
}

json::Value TaskManager::Cancel(const std::string &task_id)
{
    std::lock_guard<std::mutex> lk(impl_->mu);
    auto it = impl_->tasks.find(task_id);
    if (it == impl_->tasks.end()) return Err("task not found: " + task_id);
    if (impl_->Terminal(it->second.status))
        return Err("cannot cancel task: already in terminal status '" + it->second.status + "'");
    it->second.cancelled = true;
    it->second.status = "cancelled";
    it->second.statusMessage = "The task was cancelled by request.";
    it->second.lastUpdatedAt = NowIso8601();
    json::Value tj = impl_->TaskJson(it->second);
    impl_->cv.notify_all();
    if (impl_->notify) impl_->notify(tj);
    return tj;
}

json::Value TaskManager::Result(const std::string &task_id)
{
    std::unique_lock<std::mutex> lk(impl_->mu);
    auto it = impl_->tasks.find(task_id);
    if (it == impl_->tasks.end()) return Err("task not found: " + task_id);
    int64_t bound_ms = 600000; // 10-minute default cap so a hung worker cannot stall the router
    if (it->second.ttl > 0) bound_ms = it->second.ttl + 30000;
    bool done = impl_->cv.wait_for(lk, std::chrono::milliseconds(bound_ms), [&]() {
        auto i = impl_->tasks.find(task_id);
        return impl_->stopping || i == impl_->tasks.end() || impl_->Terminal(i->second.status);
    });
    if (impl_->stopping) return Err("server shutting down");
    if (!done) return Err("task result timed out", -32603);
    it = impl_->tasks.find(task_id);
    if (it == impl_->tasks.end()) return Err("task not found: " + task_id);
    if (!it->second.hasResult)
    {
        // cancelled before producing a result
        json::Value r = json::Value::Object();
        r.Set("isError", json::Value::Bool(true));
        json::Value c = json::Value::Object();
        c.Set("type", json::Value::String("text"));
        c.Set("text", json::Value::String("task cancelled"));
        json::Value content = json::Value::Array();
        content.Push(std::move(c));
        r.Set("content", std::move(content));
        it->second.result = std::move(r);
    }
    json::Value res = it->second.result;
    json::Value meta = json::Value::Object();
    if (const json::Value *m = res.find("_meta")) meta = *m;
    json::Value related = json::Value::Object();
    related.Set("taskId", json::Value::String(task_id));
    meta.Set("io.modelcontextprotocol/related-task", std::move(related));
    res.Set("_meta", std::move(meta));
    return res;
}

} // namespace hub
