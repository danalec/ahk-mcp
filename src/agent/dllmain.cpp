// ahk-mcp-agent-{x64|x86}.dll
//
// In-process payload loaded into unmodified AutoHotkey binaries.
// Combines:
//   - Synchronous IAT dialog shield + ExitProcess trace flusher
//   - 3-tier memory discovery (SHA-256 profile -> .rdata/.text XRef -> capabilities)
//   - Clean-room inline hooks on PreExecLine (ring trace, profiler, fast breakpoints)
//   - Named-pipe IPC command & event loop

#include "../common/encoding.h"
#include "../common/error_parse.h"
#include "../common/ipc.h"
#include "../common/json.h"
#include "../common/pe_info.h"
#include "autoit.h"
#include "autoitx.h"
#include "discovery.h"
#include "eval_bridge.h"
#include "iat_shield.h"
#include "inspector.h"
#include "key_tracker.h"
#include "keysharp.h"
#include "tracer.h"
#include "veh_guard.h"

#include <windows.h>
#include <mutex>
#include <string>
#include <vector>

namespace {

HMODULE g_module = nullptr;
volatile LONG g_started = 0;
volatile LONG g_stopping = 0;
ipc::AgentConfig g_cfg{};
std::wstring g_exe_path;
pe::Info g_pe_info;
discovery::TargetLayout g_layout;
discovery::Capabilities g_caps;
bool g_is_keysharp = false; // target is the Keysharp (.NET) interpreter (vs AutoHotkey)
bool g_is_autoit = false; // target is an AutoIt v3 interpreter (vs AutoHotkey)
bool g_is_autoitx = false; // host loaded AutoItX (automation bridge, no script loop)

std::mutex g_pipe_mu;
HANDLE g_pipe = INVALID_HANDLE_VALUE;
HANDLE g_cancel_ev = nullptr;
HANDLE g_ipc_thread = nullptr;
HANDLE g_watch_thread = nullptr;

std::mutex g_dialogs_mu;
std::vector<json::Value> g_dialogs;

bool SendPipeEvent(const json::Value &msg)
{
    std::string raw = json::Dump(msg);
    std::lock_guard<std::mutex> lock(g_pipe_mu);
    if (g_pipe == INVALID_HANDLE_VALUE)
        return false;
    return ipc::WritePipeFrame(g_pipe, raw);
}

void WriteStderrUtf8(const std::string &text)
{
    if (text.empty())
        return;
    HANDLE h = GetStdHandle(STD_ERROR_HANDLE);
    if (h && h != INVALID_HANDLE_VALUE)
    {
        DWORD written = 0;
        WriteFile(h, text.data(), (DWORD)text.size(), &written, nullptr);
    }
}

void OnDialogEvent(const iat_shield::DialogEvent &ev, void *)
{
    std::wstring script = g_cfg.script_path[0] ? std::wstring(g_cfg.script_path) : g_exe_path;
    std::string formatted = errparse::FormatDialogAsStderr(ev.message, script);
    if (formatted.empty())
        formatted = enc::WideToUtf8(ev.message);

    if (ev.is_interpreter && g_cfg.suppress_all_dialogs)
    {
        std::string line = formatted;
        if (!line.empty() && line.back() != '\n')
            line += '\n';
        WriteStderrUtf8(line);
    }

    json::Value item = json::Value::Object();
    item.Set("title", json::Value::String(enc::WideToUtf8(ev.title)));
    item.Set("raw", json::Value::String(enc::WideToUtf8(ev.message)));
    item.Set("formatted", json::Value::String(formatted));
    item.Set("isInterpreter", json::Value::Bool(ev.is_interpreter));
    item.Set("button", json::Value::Int(ev.chosen_button));

    {
        std::lock_guard<std::mutex> lock(g_dialogs_mu);
        g_dialogs.push_back(item);
    }

    json::Value pkt = json::Value::Object();
    pkt.Set("type", json::Value::String("event"));
    pkt.Set("event", json::Value::String("dialog"));
    pkt.Set("dialog", std::move(item));
    SendPipeEvent(pkt);
}

void OnProcessExit(UINT exit_code, void *)
{
    if (g_caps.mem_trace && g_cfg.trace_enabled)
    {
        json::Value pkt = json::Value::Object();
        pkt.Set("type", json::Value::String("event"));
        pkt.Set("event", json::Value::String("final_trace"));
        pkt.Set("exitCode", json::Value::Int((int64_t)(int)exit_code));
        pkt.Set("trace", g_is_keysharp ? keysharp::LineTraceJson(0, 2000)
                                       : tracer::ReadTraceJson(0, 2000, std::string(), 0));
        pkt.Set("profile", g_is_keysharp ? keysharp::ProfileJson() : tracer::GetProfileJson());
        SendPipeEvent(pkt);
    }
    if (key_tracker::HasActivity())
    {
        json::Value pkt = json::Value::Object();
        pkt.Set("type", json::Value::String("event"));
        pkt.Set("event", json::Value::String("final_key_history"));
        pkt.Set("keyHistory", g_is_keysharp
                                  ? keysharp::KeyHistoryJson(0, 500, std::string(), std::string())
                                  : key_tracker::ReadHistoryJson(0, 500, std::string(), std::string()));
        SendPipeEvent(pkt);
    }
}

void OnCrashEvent(const json::Value &rep, void *)
{
    SendPipeEvent(rep);
}

// Secondary safety net on isolated desktops for any child DLL dialog bypassing IAT.
std::wstring TextOfWindow(HWND hwnd)
{
    wchar_t buf[16384];
    DWORD_PTR copied = 0;
    if (SendMessageTimeoutW(hwnd, WM_GETTEXT, (WPARAM)_countof(buf), (LPARAM)buf,
                            SMTO_ABORTIFHUNG, 500, &copied) && copied > 0)
        return std::wstring(buf, (size_t)copied);
    int n = GetWindowTextW(hwnd, buf, (int)_countof(buf));
    return std::wstring(buf, n > 0 ? (size_t)n : 0);
}

struct FallbackScan {
    DWORD pid = 0;
    HWND go_on = nullptr;
    int best_rank = 0;
    std::wstring title;
    std::wstring message;
};

BOOL CALLBACK FallbackChildProc(HWND child, LPARAM lp)
{
    FallbackScan *s = (FallbackScan *)lp;
    wchar_t cls[64]{};
    GetClassNameW(child, cls, 63);
    std::wstring val = TextOfWindow(child);
    if (_wcsicmp(cls, L"Button") == 0)
    {
        std::wstring plain;
        for (wchar_t c : val)
            if (c != L'&')
                plain += c;
        int rank = 0;
        if (_wcsicmp(plain.c_str(), L"Continue") == 0) rank = 4;
        else if (_wcsicmp(plain.c_str(), L"Yes") == 0) rank = 3;
        else if (_wcsicmp(plain.c_str(), L"OK") == 0) rank = 2;
        else if (_wcsicmp(plain.c_str(), L"Abort") == 0) rank = 1;
        if (rank > s->best_rank)
        {
            s->best_rank = rank;
            s->go_on = child;
        }
        return TRUE;
    }
    if (val.size() > s->message.size())
        s->message = val;
    return TRUE;
}

BOOL CALLBACK FallbackDeskProc(HWND hwnd, LPARAM lp)
{
    FallbackScan *s = (FallbackScan *)lp;
    DWORD wpid = 0;
    GetWindowThreadProcessId(hwnd, &wpid);
    if (wpid != s->pid || !IsWindowVisible(hwnd))
        return TRUE;
    wchar_t cls[64]{};
    GetClassNameW(hwnd, cls, 63);
    if (_wcsicmp(cls, L"#32770") != 0)
        return TRUE;

    FallbackScan local;
    local.pid = s->pid;
    local.title = TextOfWindow(hwnd);
    local.message = local.title;
    EnumChildWindows(hwnd, FallbackChildProc, (LPARAM)&local);
    if (!local.go_on)
        return TRUE;
    bool is_interp = iat_shield::LooksLikeInterpreterMessage(local.message);
    if (!is_interp && !iat_shield::GetSuppressAll())
        return TRUE;

    static ULONGLONG last_tick = 0;
    static HWND last_hwnd = nullptr;
    ULONGLONG now = GetTickCount64();
    if (hwnd == last_hwnd && (now - last_tick) < 250)
        return TRUE;
    last_hwnd = hwnd;
    last_tick = now;

    iat_shield::DialogEvent ev;
    ev.title = local.title;
    ev.message = local.message;
    ev.is_interpreter = is_interp;
    ev.chosen_button = GetDlgCtrlID(local.go_on);
    OnDialogEvent(ev, nullptr);
    SendMessageTimeoutW(local.go_on, BM_CLICK, 0, 0, SMTO_ABORTIFHUNG, 1000, nullptr);
    return TRUE;
}

DWORD WINAPI WatchThreadProc(LPVOID)
{
    HDESK desk = GetThreadDesktop(GetCurrentThreadId());
    DWORD pid = GetCurrentProcessId();
    while (!InterlockedCompareExchange(&g_stopping, 0, 0))
    {
        if (iat_shield::GetSuppressAll())
        {
            FallbackScan scan;
            scan.pid = pid;
            EnumDesktopWindows(desk, FallbackDeskProc, (LPARAM)&scan);
        }
        Sleep(40);
    }
    return 0;
}

json::Value HandleCommand(const json::Value &req)
{
    const json::Value *cmd_v = req.find("cmd");
    std::string cmd = cmd_v ? cmd_v->AsString() : std::string();

    json::Value resp = json::Value::Object();
    resp.Set("type", json::Value::String("reply"));
    if (const json::Value *id_v = req.find("id"))
        resp.Set("id", *id_v);

    if (cmd == "ping")
    {
        resp.Set("ok", json::Value::Bool(true));
        resp.Set("pid", json::Value::Int((int64_t)GetCurrentProcessId()));
        return resp;
    }
    if (cmd == "get_dialogs")
    {
        json::Value arr = json::Value::Array();
        {
            std::lock_guard<std::mutex> lock(g_dialogs_mu);
            arr.items = g_dialogs;
        }
        resp.Set("ok", json::Value::Bool(true));
        resp.Set("dialogs", std::move(arr));
        return resp;
    }
    if (cmd == "set_suppress")
    {
        bool sup = req.find("suppress") ? req.find("suppress")->AsBool(true) : true;
        g_cfg.suppress_all_dialogs = sup ? 1u : 0u;
        iat_shield::SetSuppressAll(sup);
        resp.Set("ok", json::Value::Bool(true));
        return resp;
    }
    if (cmd == "gui_render")
    {
        std::string action = req.find("action") ? enc::ToLowerAscii(req.find("action")->AsString()) : "list";
        if (action.empty())
            action = "list";
        HWND target_hwnd = nullptr;
        if (const json::Value *hv = req.find("hwnd"))
        {
            if (hv->IsNumber())
                target_hwnd = (HWND)(uintptr_t)hv->AsInt64(0);
            else if (hv->IsString() && !hv->AsString().empty())
                target_hwnd = (HWND)(uintptr_t)strtoull(hv->AsString().c_str(), nullptr, 0);
        }

        std::vector<json::Value> dlgs;
        {
            std::lock_guard<std::mutex> lock(g_dialogs_mu);
            dlgs = g_dialogs;
        }

        // Keysharp GUIs are WinForms windows tracked by the inline user32 hooks; the AHK
        // inspector does not know them, so list from the shield's tracked windows.
        auto gui_windows = [&](bool inspect) -> json::Value {
            if (!g_is_keysharp)
                return inspector::InspectGuiWindows(target_hwnd, inspect, dlgs);
            json::Value out = json::Value::Object();
            out.Set("ok", json::Value::Bool(true));
            out.Set("renderGui", json::Value::Bool(iat_shield::GetRenderGui()));
            json::Value arr = json::Value::Array();
            for (const auto &w : iat_shield::SnapshotTrackedWindows())
            {
                if (target_hwnd && w.hwnd != target_hwnd)
                    continue;
                json::Value g = json::Value::Object();
                char hb[32];
                snprintf(hb, sizeof(hb), "0x%llX", (unsigned long long)(uintptr_t)w.hwnd);
                g.Set("hwnd", json::Value::String(hb));
                g.Set("class", json::Value::String(enc::WideToUtf8(w.cls)));
                g.Set("title", json::Value::String(enc::WideToUtf8(w.title)));
                g.Set("suppressedShow", json::Value::Bool(w.suppressed_show));
                arr.Push(std::move(g));
            }
            out.Set("guis", std::move(arr));
            return out;
        };

        json::Value data = json::Value::Object();
        if (action == "configure")
        {
            if (const json::Value *rv = req.find("renderGui"))
            {
                bool rg = rv->AsBool(false);
                g_cfg.render_gui = rg ? 1u : 0u;
                iat_shield::SetRenderGui(rg);
            }
            if (const json::Value *sv = req.find("suppressDialogs"))
            {
                bool sd = sv->AsBool(true);
                g_cfg.suppress_all_dialogs = sd ? 1u : 0u;
                iat_shield::SetSuppressAll(sd);
            }
            data = gui_windows(false);
        }
        else if (action == "show" || action == "hide")
        {
            bool vis = (action == "show");
            bool rendered = iat_shield::RenderWindow(target_hwnd, vis);
            data = gui_windows(false);
            data.Set("rendered", json::Value::Bool(rendered));
            data.Set("requestedVisible", json::Value::Bool(vis));
        }
        else if (action == "inspect")
        {
            data = gui_windows(true);
        }
        else
        {
            data = gui_windows(false);
        }
        data.Set("action", json::Value::String(action));
        data.Set("type", json::Value::String("reply"));
        if (const json::Value *id_v = req.find("id"))
            data.Set("id", *id_v);
        return data;
    }
    if (cmd == "trace_control")
    {
        bool enabled = req.find("enabled") ? req.find("enabled")->AsBool(true) : true;
        bool clear = req.find("clear") ? req.find("clear")->AsBool(false) : false;
        if (g_is_autoit)
        {
            json::Value data = autoit::TraceControl(enabled, clear);
            data.Set("type", json::Value::String("reply"));
            if (const json::Value *id_v = req.find("id"))
                data.Set("id", *id_v);
            return data;
        }
        uint32_t cap = req.find("capacity") ? (uint32_t)req.find("capacity")->AsInt64(0) : 0;
        tracer::Control(enabled, clear, cap);
        g_cfg.trace_enabled = enabled ? 1u : 0u;
        if (const json::Value *tc = req.find("traceCalls"))
            tracer::SetTraceCalls(tc->AsBool(false));
        if (const json::Value *wc = req.find("win32Categories"))
        {
            if (wc->IsArray())
            {
                std::vector<std::string> cats;
                for (const auto &it : wc->items)
                    if (it.IsString()) cats.push_back(it.AsString());
                tracer::SetWin32Categories(cats);
            }
        }
        resp.Set("ok", json::Value::Bool(true));
        resp.Set("enabled", json::Value::Bool(enabled));
        return resp;
    }
    if (cmd == "trace_read")
    {
        uint64_t since = req.find("sinceSeq") ? (uint64_t)req.find("sinceSeq")->AsInt64(0) : 0;
        size_t max_ev = req.find("maxEvents") ? (size_t)req.find("maxEvents")->AsInt64(200) : 200;
        if (g_is_autoit)
        {
            json::Value data = autoit::TraceRead(since, max_ev);
            data.Set("type", json::Value::String("reply"));
            if (const json::Value *id_v = req.find("id"))
                data.Set("id", *id_v);
            return data;
        }
        std::string ffilter = req.find("fileFilter") ? req.find("fileFilter")->AsString() : std::string();
        int kfilter = req.find("kindFilter") ? (int)req.find("kindFilter")->AsInt64(0) : 0;
        json::Value data = g_is_keysharp ? keysharp::LineTraceJson(since, max_ev)
                                       : tracer::ReadTraceJson(since, max_ev, ffilter, kfilter);
        data.Set("type", json::Value::String("reply"));
        if (const json::Value *id_v = req.find("id"))
            data.Set("id", *id_v);
        return data;
    }
    if (cmd == "profile_get")
    {
        json::Value data = g_is_keysharp ? keysharp::ProfileJson() : tracer::GetProfileJson();
        data.Set("type", json::Value::String("reply"));
        if (const json::Value *id_v = req.find("id"))
            data.Set("id", *id_v);
        return data;
    }
    if (cmd == "bp_rule_set")
    {
        tracer::BreakpointRule r;
        r.bp_id = req.find("id_bp") ? (int)req.find("id_bp")->AsInt64(0) : 0;
        r.file_lower = req.find("file") ? req.find("file")->AsString() : std::string();
        r.line_number = req.find("line") ? (uint32_t)req.find("line")->AsInt64(0) : 0;
        r.log_message = req.find("logMessage") ? req.find("logMessage")->AsString() : std::string();
        r.is_logpoint = !r.log_message.empty();
        r.hit_condition = req.find("hitCondition") ? req.find("hitCondition")->AsString() : std::string();
        r.hit_value = req.find("hitValue") ? req.find("hitValue")->AsInt64(0) : 0;
        r.condition = req.find("condition") ? req.find("condition")->AsString() : std::string();
        tracer::SetBreakpointRule(r);
        resp.Set("ok", json::Value::Bool(true));
        return resp;
    }
    if (cmd == "bp_rule_remove")
    {
        int bp_id = req.find("id_bp") ? (int)req.find("id_bp")->AsInt64(0) : 0;
        tracer::RemoveBreakpointRule(bp_id);
        resp.Set("ok", json::Value::Bool(true));
        return resp;
    }
    if (cmd == "live_attach_connect")
    {
        uint16_t port = req.find("port") ? (uint16_t)req.find("port")->AsInt64(0) : 0;
        json::Value data = inspector::LiveAttachConnect(port);
        data.Set("type", json::Value::String("reply"));
        if (const json::Value *id_v = req.find("id"))
            data.Set("id", *id_v);
        return data;
    }
    if (cmd == "symbols_list")
    {
        json::Value data = g_is_keysharp ? keysharp::SymbolsList()
                         : g_is_autoit ? autoit::SymbolsList()
                                       : inspector::EnumerateSymbols(g_layout);
        data.Set("type", json::Value::String("reply"));
        if (const json::Value *id_v = req.find("id"))
            data.Set("id", *id_v);
        return data;
    }
    if (cmd == "runtime_inspect")
    {
        std::string aspect = req.find("aspect") ? req.find("aspect")->AsString() : "all";
        std::vector<json::Value> dlgs;
        {
            std::lock_guard<std::mutex> lock(g_dialogs_mu);
            dlgs = g_dialogs;
        }
        json::Value data = g_is_autoitx ? autoitx::RuntimeInspect()
                           : g_is_autoit ? autoit::RuntimeInspect(aspect)
                           : g_is_keysharp ? keysharp::RuntimeInspect(aspect)
                                           : inspector::InspectRuntime(g_layout, aspect, dlgs);
        data.Set("type", json::Value::String("reply"));
        if (const json::Value *id_v = req.find("id"))
            data.Set("id", *id_v);
        return data;
    }
    if (cmd == "autoitx_list")
    {
        json::Value data = autoitx::List();
        data.Set("type", json::Value::String("reply"));
        if (const json::Value *id_v = req.find("id"))
            data.Set("id", *id_v);
        return data;
    }
    if (cmd == "autoitx_call")
    {
        std::string fn = req.find("func") ? req.find("func")->AsString() : std::string();
        std::vector<json::Value> args_vec;
        if (const json::Value *av = req.find("args"))
            if (av->IsArray())
                args_vec = av->items;
        json::Value data = autoitx::Call(fn, args_vec);
        data.Set("type", json::Value::String("reply"));
        if (const json::Value *id_v = req.find("id"))
            data.Set("id", *id_v);
        return data;
    }
    if (cmd == "eval")
    {
        std::string expr = req.find("expr") ? req.find("expr")->AsString() : std::string();
        bool defer = req.find("defer") ? req.find("defer")->AsBool(false) : false;
        json::Value data = g_is_autoitx ? autoitx::Eval(expr)
                           : g_is_autoit ? autoit::Eval(expr, defer)
                           : g_is_keysharp ? keysharp::Eval(expr, defer)
                                           : eval_bridge::EvalOnMainThread(g_layout, expr, defer);
        data.Set("type", json::Value::String("reply"));
        if (const json::Value *id_v = req.find("id"))
            data.Set("id", *id_v);
        return data;
    }
    if (cmd == "call")
    {
        std::string fn = req.find("func") ? req.find("func")->AsString() : std::string();
        bool defer = req.find("defer") ? req.find("defer")->AsBool(false) : false;
        std::vector<json::Value> args_vec;
        if (const json::Value *av = req.find("args"))
        {
            if (av->IsArray())
                args_vec = av->items;
        }
        json::Value data = g_is_keysharp ? keysharp::Call(fn, args_vec, defer)
                         : g_is_autoit ? autoit::Call(fn, args_vec, defer)
                                       : eval_bridge::CallOnMainThread(g_layout, fn, args_vec, defer);
        data.Set("type", json::Value::String("reply"));
        if (const json::Value *id_v = req.find("id"))
            data.Set("id", *id_v);
        return data;
    }
    if (cmd == "safepoint_collect")
    {
        int64_t ticket = req.find("ticket") ? req.find("ticket")->AsInt64(0) : 0;
        json::Value data = json::Value::Object();
        json::Value res;
        if (eval_bridge::CollectDeferred(ticket, res) || key_tracker::CollectDeferred(ticket, res))
            data = std::move(res);
        else
        {
            data.Set("ok", json::Value::Bool(false));
            data.Set("error", json::Value::String("deferred safepoint not yet completed"));
        }
        data.Set("type", json::Value::String("reply"));
        if (const json::Value *id_v = req.find("id"))
            data.Set("id", *id_v);
        return data;
    }
    if (cmd == "watchpoint_set")
    {
        uint64_t addr = 0;
        if (const json::Value *av = req.find("address"))
        {
            if (av->IsNumber()) addr = (uint64_t)av->AsInt64(0);
            else if (av->IsString()) addr = (uint64_t)strtoull(av->AsString().c_str(), nullptr, 0);
        }
        std::string var_name = req.find("var") ? req.find("var")->AsString() : std::string();
        int sz = req.find("size") ? (int)req.find("size")->AsInt64(0) : 0;
        std::string mode = req.find("mode") ? req.find("mode")->AsString() : "write";
        bool pause_on_hit = req.find("pauseOnHit") ? req.find("pauseOnHit")->AsBool(false) : false;
        // Keysharp globals are managed static fields; resolve the name to an address via
        // the bridge (ldsflda) since the AHK layout does not know them.
        if (g_is_keysharp && addr == 0 && !var_name.empty() && keysharp::GetLayout().bridge_ready)
        {
            uint64_t kaddr = 0;
            int ksz = sz;
            if (keysharp::ResolveWatchpointAddr(var_name, kaddr, ksz))
            {
                addr = kaddr;
                if (sz == 0)
                    sz = ksz;
            }
        }
        json::Value data = g_is_autoit ? autoit::WatchpointSet(addr, sz, mode)
                                       : veh_guard::SetWatchpoint(g_layout, addr, var_name, sz, mode, pause_on_hit);
        data.Set("type", json::Value::String("reply"));
        if (const json::Value *id_v = req.find("id"))
            data.Set("id", *id_v);
        return data;
    }
    if (cmd == "watchpoint_remove")
    {
        int slot = req.find("slot") ? (int)req.find("slot")->AsInt64(-1) : -1;
        json::Value data = g_is_autoit ? autoit::WatchpointRemove(slot)
                                       : veh_guard::RemoveWatchpoint(slot);
        data.Set("type", json::Value::String("reply"));
        if (const json::Value *id_v = req.find("id"))
            data.Set("id", *id_v);
        return data;
    }
    if (cmd == "memory_read")
    {
        uint64_t addr = 0;
        if (const json::Value *av = req.find("address"))
        {
            if (av->IsNumber()) addr = (uint64_t)av->AsInt64(0);
            else if (av->IsString()) addr = (uint64_t)strtoull(av->AsString().c_str(), nullptr, 0);
        }
        size_t sz = req.find("size") ? (size_t)req.find("size")->AsInt64(64) : 64;
        std::string fmt = req.find("format") ? req.find("format")->AsString() : "hex";
        json::Value data = inspector::ReadMemory(addr, sz, fmt);
        data.Set("type", json::Value::String("reply"));
        if (const json::Value *id_v = req.find("id"))
            data.Set("id", *id_v);
        return data;
    }
    if (cmd == "modules_list")
    {
        json::Value data = g_is_keysharp ? keysharp::ModulesList() : inspector::ListModules(g_layout);
        data.Set("type", json::Value::String("reply"));
        if (const json::Value *id_v = req.find("id"))
            data.Set("id", *id_v);
        return data;
    }
    if (cmd == "key_history")
    {
        std::string action = req.find("action") ? enc::ToLowerAscii(req.find("action")->AsString()) : "read";
        if (action.empty())
            action = "read";
        json::Value data = json::Value::Object();
        if (action == "read")
        {
            uint64_t since = req.find("sinceSeq") ? (uint64_t)req.find("sinceSeq")->AsInt64(0) : 0;
            size_t max_ev = req.find("maxEvents") ? (size_t)req.find("maxEvents")->AsInt64(200) : 200;
            std::string fk = req.find("filterKey") ? req.find("filterKey")->AsString() : std::string();
            std::string ft = req.find("filterType") ? req.find("filterType")->AsString() : std::string();
            data = g_is_keysharp ? keysharp::KeyHistoryJson(since, max_ev, fk, ft)
                               : key_tracker::ReadHistoryJson(since, max_ev, fk, ft);
        }
        else if (action == "clear")
        {
            if (g_is_keysharp)
                keysharp::ClearKeyHistory();
            else
                key_tracker::ClearHistory();
            data.Set("ok", json::Value::Bool(true));
        }
        else if (action == "hotkeys")
        {
            data = key_tracker::ListHotkeysJson();
        }
        else if (action == "hooks")
        {
            data = key_tracker::ListHooksJson();
        }
        else if (action == "toggle_hooks" || action == "reclaim_hooks")
        {
            bool reclaim = (action == "reclaim_hooks") || (req.find("reclaim") ? req.find("reclaim")->AsBool(false) : false);
            bool enable = (action == "reclaim_hooks") ? true : (req.find("enabled") ? req.find("enabled")->AsBool(true) : true);
            bool defer = g_is_keysharp ? false : (req.find("defer") ? req.find("defer")->AsBool(false) : false);
            data = key_tracker::ToggleHooks(enable, reclaim, defer);
        }
        else if (action == "dispatch")
        {
            std::string key = req.find("key") ? req.find("key")->AsString() : std::string();
            uint32_t vk = req.find("vk") ? (uint32_t)req.find("vk")->AsInt64(0) : 0;
            std::string mods = req.find("modifiers") ? req.find("modifiers")->AsString() : std::string();
            std::string ev_mode = req.find("event") ? req.find("event")->AsString() : "press";
            std::string src_mode = req.find("source") ? req.find("source")->AsString() : "auto";
            bool defer = g_is_keysharp ? false : (req.find("defer") ? req.find("defer")->AsBool(false) : false);
            data = key_tracker::DispatchKey(key, vk, mods, ev_mode, defer, src_mode);
        }
        else if (action == "conflicts")
        {
            data = key_tracker::ListHotkeysJson();
        }
        else
        {
            data.Set("ok", json::Value::Bool(false));
            data.Set("error", json::Value::String("unknown key_history action: " + action));
        }
        data.Set("action", json::Value::String(action));
        data.Set("type", json::Value::String("reply"));
        if (const json::Value *id_v = req.find("id"))
            data.Set("id", *id_v);
        return data;
    }
    if (g_is_autoit && cmd == "bp_set")
    {
        uint32_t line = req.find("line") ? (uint32_t)req.find("line")->AsInt64(0) : 0;
        json::Value data = autoit::BreakpointSet(line);
        data.Set("type", json::Value::String("reply"));
        if (const json::Value *id_v = req.find("id")) data.Set("id", *id_v);
        return data;
    }
    if (g_is_autoit && cmd == "bp_remove")
    {
        int id = req.find("id_bp") ? (int)req.find("id_bp")->AsInt64(0) : 0;
        json::Value data = autoit::BreakpointRemove(id);
        data.Set("type", json::Value::String("reply"));
        if (const json::Value *id_v = req.find("id")) data.Set("id", *id_v);
        return data;
    }
    if (g_is_autoit && cmd == "bp_list")
    {
        json::Value data = autoit::BreakpointList();
        data.Set("type", json::Value::String("reply"));
        if (const json::Value *id_v = req.find("id")) data.Set("id", *id_v);
        return data;
    }
    if (g_is_autoit && (cmd == "pause" || cmd == "continue" || cmd == "step"))
    {
        json::Value data = cmd == "pause" ? autoit::Pause()
                         : cmd == "continue" ? autoit::Continue()
                         : autoit::Step();
        data.Set("type", json::Value::String("reply"));
        if (const json::Value *id_v = req.find("id")) data.Set("id", *id_v);
        return data;
    }
    if (g_is_autoit && cmd == "is_paused")
    {
        json::Value data = json::Value::Object();
        data.Set("ok", json::Value::Bool(true));
        data.Set("paused", json::Value::Bool(autoit::IsPaused()));
        data.Set("line", json::Value::Int((int64_t)autoit::PausedLine()));
        data.Set("type", json::Value::String("reply"));
        if (const json::Value *id_v = req.find("id")) data.Set("id", *id_v);
        return data;
    }
    if (cmd == "detach")
    {
        InterlockedExchange(&g_stopping, 1);
        if (g_is_keysharp)
        {
            keysharp::Shutdown();
            key_tracker::Uninstall(true);
            iat_shield::UninstallInlineUser32Hooks();
            iat_shield::UninstallInlineExitHook();
            veh_guard::Shutdown();
        }
        else if (g_is_autoit)
        {
            autoit::Continue(); // unpark a paused script thread before shutdown
            autoit::Shutdown();
        }
        else
        {
            veh_guard::Shutdown();
            inspector::Shutdown();
            tracer::Shutdown();
            key_tracker::Uninstall(true);
        }
        iat_shield::Uninstall();
        resp.Set("ok", json::Value::Bool(true));
        return resp;
    }

    resp.Set("ok", json::Value::Bool(false));
    resp.Set("error", json::Value::String("unknown payload command: " + cmd));
    return resp;
}

DWORD WINAPI IpcThreadProc(LPVOID)
{
    // AutoItX engine state is per-thread: initialize on this IPC thread so the
    // AU3_* calls served below run on the same thread that called AU3_Init.
    if (g_is_autoitx)
        autoitx::InitEngine();
    for (;;)
    {
        if (InterlockedCompareExchange(&g_stopping, 0, 0))
            break;
        std::string raw;
        if (!ipc::ReadPipeFrame(g_pipe, raw, g_cancel_ev))
            break;
        json::Value req;
        if (!json::Parse(raw, req) || !req.IsObject())
            continue;
        json::Value resp = HandleCommand(req);
        SendPipeEvent(resp);
        if (req.find("cmd") && req.find("cmd")->AsString() == "detach")
        {
            if (g_cancel_ev)
                SetEvent(g_cancel_ev);
            if (g_watch_thread)
            {
                WaitForSingleObject(g_watch_thread, 1500);
                CloseHandle(g_watch_thread);
                g_watch_thread = nullptr;
            }
            if (g_cancel_ev)
            {
                CloseHandle(g_cancel_ev);
                g_cancel_ev = nullptr;
            }
            {
                std::lock_guard<std::mutex> lock(g_pipe_mu);
                if (g_pipe != INVALID_HANDLE_VALUE)
                {
                    CloseHandle(g_pipe);
                    g_pipe = INVALID_HANDLE_VALUE;
                }
            }
            InterlockedExchange(&g_stopping, 0);
            InterlockedExchange(&g_started, 0);
            break;
        }
    }
    return 0;
}

} // namespace

extern "C" {

#ifndef _WIN64
#pragma comment(linker, "/EXPORT:Start=_Start@4")
#pragma comment(linker, "/EXPORT:Stop=_Stop@0")
#endif

__declspec(dllexport) int __stdcall Start(const ipc::AgentConfig *cfg)
{
    if (InterlockedCompareExchange(&g_started, 1, 0) != 0)
        return 1;
    if (!cfg || cfg->magic != ipc::kAgentMagic)
        return 0;
    g_cfg = *cfg;

    wchar_t buf[MAX_PATH * 4];
    DWORD n = GetModuleFileNameW(nullptr, buf, (DWORD)_countof(buf));
    g_exe_path.assign(buf, (size_t)n);
    pe::InspectFile(g_exe_path, g_pe_info);
    g_is_keysharp = keysharp::Detect(g_pe_info, g_exe_path);
    g_is_autoit = autoit::Detect(g_pe_info, g_exe_path);
    g_is_autoitx = (g_cfg.autoitx_host != 0) && autoitx::Detect();

    if (g_cfg.suppress_all_dialogs)
        SetErrorMode(SEM_FAILCRITICALERRORS | SEM_NOGPFAULTERRORBOX | SEM_NOOPENFILEERRORBOX);

    g_caps = discovery::Capabilities{};
    g_caps.dbgp = (g_cfg.debug_port != 0);
    g_caps.iat_dialogs = (g_cfg.install_hooks != 0);

    if (g_cfg.install_hooks)
    {
        iat_shield::Install(g_cfg.suppress_all_dialogs != 0,
                            g_cfg.render_gui != 0,
                            OnDialogEvent, nullptr,
                            OnProcessExit, nullptr);
        if (g_is_keysharp)
        {
            // Keysharp backend: dialog shield (above) + inline key_tracker hooks (since .NET
            // P/Invoke bypasses the IAT) + CLR bridge.
            iat_shield::InstallInlineUser32Hooks();
            iat_shield::InstallInlineExitHook();
            key_tracker::InstallInlineUser32Hooks(g_module, g_cfg.block_hooks != 0);
            key_tracker::SetMainThreadRunner(&keysharp::RunOnMainThread);
            keysharp::Initialize(g_cfg, g_pe_info, g_caps);
            // VEH crash telemetry + DR0-DR3 hardware watchpoints work on any address;
            // Keysharp globals are resolved to static-field addresses via the bridge.
            if (veh_guard::Initialize(g_layout, OnCrashEvent, nullptr))
            {
                g_caps.veh_crash = true;
                g_caps.hw_watchpoints = true;
            }
        }
        else if (g_is_autoitx)
        {
            // AutoItX automation bridge: the host loaded the DLL + AU3_Init; expose
            // the curated AU3_* exports. No script loop, so no tracer/eval safepoint.
            autoitx::Initialize(g_cfg, g_caps);
        }
        else if (g_is_autoit)
        {
            // AutoIt v3 backend: dialog shield (above) + hidden-window safepoint +
            // SHA-pinned eval. AHK-specific tracer/inspector/VEH do not apply.
            autoit::Initialize(g_cfg, g_pe_info, g_caps);
        }
        else
        {
            key_tracker::Install(g_module, g_cfg.block_hooks != 0);
            discovery::Initialize(g_cfg.profiles_dir, g_pe_info, g_layout, g_caps);
            if (g_caps.mem_trace)
            {
                if (!tracer::Initialize(g_layout, g_cfg.trace_enabled != 0,
                                        g_cfg.trace_capacity, g_cfg.fast_trace_bypass != 0))
                {
                    g_caps.mem_trace = false;
                }
                else if (g_cfg.win32_categories_mask != 0)
                {
                    tracer::SetWin32CategoriesMask(g_cfg.win32_categories_mask);
                }
            }
            inspector::Initialize(g_layout);
            if (veh_guard::Initialize(g_layout, OnCrashEvent, nullptr))
            {
                g_caps.veh_crash = true;
                g_caps.hw_watchpoints = true;
            }
        }
    }

    g_cancel_ev = CreateEventW(nullptr, TRUE, FALSE, nullptr);

    if (g_cfg.pipe_name[0])
    {
        HANDLE h = ipc::ConnectNamedPipeClient(g_cfg.pipe_name, 5000);
        if (h != INVALID_HANDLE_VALUE)
        {
            {
                std::lock_guard<std::mutex> lock(g_pipe_mu);
                g_pipe = h;
            }
            json::Value hello = json::Value::Object();
            hello.Set("type", json::Value::String("hello"));
            hello.Set("pid", json::Value::Int((int64_t)GetCurrentProcessId()));
            hello.Set("bits", json::Value::Int(g_pe_info.bits ? g_pe_info.bits : (int)(sizeof(void *) * 8)));
            hello.Set("version", json::Value::String(g_pe_info.file_version));
            hello.Set("sha256", json::Value::String(g_pe_info.sha256));
            hello.Set("imageBase", json::Value::Int((int64_t)(uintptr_t)GetModuleHandleW(nullptr)));
            hello.Set("profileMatched", json::Value::Bool(g_layout.profile_matched));
            hello.Set("profileName", json::Value::String(g_layout.profile_name));
            hello.Set("runtime", json::Value::String(
                g_is_keysharp ? "Keysharp"
                              : (g_is_autoitx ? "AutoItX" : (g_is_autoit ? "AutoIt" : "AutoHotkey"))));
            hello.Set("capabilities", discovery::CapabilitiesToJson(g_caps));
            SendPipeEvent(hello);

            g_ipc_thread = CreateThread(nullptr, 0, IpcThreadProc, nullptr, 0, nullptr);
        }
    }

    g_watch_thread = CreateThread(nullptr, 0, WatchThreadProc, nullptr, 0, nullptr);
    return 1;
}

__declspec(dllexport) void __stdcall Stop()
{
    InterlockedExchange(&g_stopping, 1);
    if (g_cancel_ev)
        SetEvent(g_cancel_ev);
    if (g_is_keysharp)
    {
        keysharp::Shutdown();
        key_tracker::Uninstall();
        iat_shield::UninstallInlineUser32Hooks();
        iat_shield::UninstallInlineExitHook();
        veh_guard::Shutdown();
    }
    else if (g_is_autoitx)
    {
        autoitx::Shutdown();
    }
    else if (g_is_autoit)
    {
        autoit::Shutdown();
    }
    else
    {
        veh_guard::Shutdown();
        inspector::Shutdown();
        tracer::Shutdown();
        key_tracker::Uninstall();
    }
    iat_shield::Uninstall();
    if (g_ipc_thread)
    {
        WaitForSingleObject(g_ipc_thread, 2000);
        CloseHandle(g_ipc_thread);
        g_ipc_thread = nullptr;
    }
    if (g_cancel_ev)
    {
        CloseHandle(g_cancel_ev);
        g_cancel_ev = nullptr;
    }
    if (g_watch_thread)
    {
        WaitForSingleObject(g_watch_thread, 2000);
        CloseHandle(g_watch_thread);
        g_watch_thread = nullptr;
    }
    {
        std::lock_guard<std::mutex> lock(g_pipe_mu);
        if (g_pipe != INVALID_HANDLE_VALUE)
        {
            CloseHandle(g_pipe);
            g_pipe = INVALID_HANDLE_VALUE;
        }
    }
    if (g_cancel_ev)
    {
        CloseHandle(g_cancel_ev);
        g_cancel_ev = nullptr;
    }
}

} // extern "C"

BOOL APIENTRY DllMain(HMODULE module, DWORD reason, LPVOID)
{
    if (reason == DLL_PROCESS_ATTACH)
    {
        g_module = module;
        DisableThreadLibraryCalls(module);
    }
    return TRUE;
}
