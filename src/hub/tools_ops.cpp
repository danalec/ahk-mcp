// SPDX-License-Identifier: AGPL-3.0-only
// Per-tool settings (disable/aliases), usage analytics, and a rotating debug
// journal for the ahk-mcp hub.

#include "tools_internal.h"
#include <windows.h>
#include <cstdio>
#include <sstream>

namespace hub {
namespace {

std::string ExeDirOps()
{
    wchar_t buf[4096];
    DWORD n = GetModuleFileNameW(nullptr, buf, 4096);
    std::wstring p(buf, n);
    size_t slash = p.find_last_of(L"\\/");
    return enc::WideToUtf8(slash == std::wstring::npos ? p : p.substr(0, slash));
}

std::string NowStamp()
{
    SYSTEMTIME st;
    GetLocalTime(&st);
    char buf[40];
    snprintf(buf, sizeof(buf), "%04u-%02u-%02u %02u:%02u:%02u",
             (unsigned)st.wYear, (unsigned)st.wMonth, (unsigned)st.wDay,
             (unsigned)st.wHour, (unsigned)st.wMinute, (unsigned)st.wSecond);
    return std::string(buf);
}

} // namespace

void ToolRegistry::ConfigureToolSettings(const std::set<std::string> &disabled,
                                         const std::map<std::string, std::string> &aliases)
{
    std::lock_guard<std::mutex> lk(settings_mu_);
    disabled_ = disabled;
    aliases_ = aliases;
}

void ToolRegistry::RecordCall(const std::string &name, const json::Value &res, uint64_t ms)
{
    bool is_err = res.find("isError") && res.find("isError")->AsBool(false);
    bool ok_false = res.find("ok") && !res.find("ok")->AsBool(true);
    bool failed = is_err || ok_false;
    std::lock_guard<std::mutex> lk(stats_mu_);
    auto &s = stats_[name];
    s.calls++;
    s.total_ms += (int64_t)ms;
    if (failed) s.fail++; else s.success++;

    // Rotating debug journal (best-effort; never fails the tool call).
    std::string dir = ExeDirOps() + "\\..\\logs";
    CreateDirectoryW(enc::Utf8ToWide(dir).c_str(), nullptr);
    std::string path = dir + "\\ahk-mcp.log";
    std::wstring wp = enc::Utf8ToWide(path);
    WIN32_FILE_ATTRIBUTE_DATA fad{};
    if (GetFileAttributesExW(wp.c_str(), GetFileExInfoStandard, &fad) &&
        ((uint64_t)fad.nFileSizeHigh << 32 | fad.nFileSizeLow) > 512 * 1024)
    {
        std::wstring bak = wp + L".1";
        DeleteFileW(bak.c_str());
        MoveFileW(wp.c_str(), bak.c_str());
    }
    HANDLE h = CreateFileW(wp.c_str(), FILE_APPEND_DATA, FILE_SHARE_READ, nullptr,
                           OPEN_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (h != INVALID_HANDLE_VALUE)
    {
        std::string line = NowStamp() + " " + name + (failed ? " ERR" : " OK") +
                           " " + std::to_string(ms) + "ms\n";
        DWORD wr = 0;
        WriteFile(h, line.data(), (DWORD)line.size(), &wr, nullptr);
        CloseHandle(h);
    }
}

json::Value ToolRegistry::ToolAnalytics(const json::Value &args)
{
    const json::Value *av = args.find("action");
    std::string action = (av && av->IsString()) ? av->AsString() : "summary";
    std::lock_guard<std::mutex> lk(stats_mu_);
    json::Value out = json::Value::Object();
    out.Set("ok", json::Value::Bool(true));
    out.Set("action", json::Value::String(action));
    if (action == "reset")
    {
        stats_.clear();
        out.Set("reset", json::Value::Bool(true));
        return out;
    }
    int64_t calls = 0, success = 0, fail = 0;
    json::Value tools = json::Value::Array();
    for (const auto &kv : stats_)
    {
        const ToolStat &s = kv.second;
        calls += s.calls; success += s.success; fail += s.fail;
        json::Value t = json::Value::Object();
        t.Set("name", json::Value::String(kv.first));
        t.Set("calls", json::Value::Int(s.calls));
        t.Set("success", json::Value::Int(s.success));
        t.Set("fail", json::Value::Int(s.fail));
        t.Set("avgMs", json::Value::Int(s.calls ? s.total_ms / s.calls : 0));
        tools.Push(std::move(t));
    }
    out.Set("totalCalls", json::Value::Int(calls));
    out.Set("totalSuccess", json::Value::Int(success));
    out.Set("totalFail", json::Value::Int(fail));
    out.Set("tools", std::move(tools));
    return out;
}

std::string ToolRegistry::PrometheusMetrics()
{
    std::lock_guard<std::mutex> lk(stats_mu_);
    std::ostringstream oss;
    oss << "# HELP ahk_mcp_tool_calls_total Total tool calls.\n"
        << "# TYPE ahk_mcp_tool_calls_total counter\n";
    for (const auto &kv : stats_)
        oss << "ahk_mcp_tool_calls_total{tool=\"" << kv.first << "\"} " << kv.second.calls << "\n";
    oss << "# HELP ahk_mcp_tool_failures_total Failed tool calls.\n"
        << "# TYPE ahk_mcp_tool_failures_total counter\n";
    for (const auto &kv : stats_)
        oss << "ahk_mcp_tool_failures_total{tool=\"" << kv.first << "\"} " << kv.second.fail << "\n";
    oss << "# HELP ahk_mcp_tool_duration_ms_total Cumulative tool duration in ms.\n"
        << "# TYPE ahk_mcp_tool_duration_ms_total counter\n";
    for (const auto &kv : stats_)
        oss << "ahk_mcp_tool_duration_ms_total{tool=\"" << kv.first << "\"} " << kv.second.total_ms << "\n";
    return oss.str();
}

json::Value ToolRegistry::ToolToolSettings(const json::Value &args)
{
    const json::Value *av = args.find("action");
    std::string action = (av && av->IsString()) ? av->AsString() : "get";
    auto str = [&](const char *k) -> std::string {
        const json::Value *v = args.find(k);
        return (v && v->IsString()) ? v->AsString() : std::string();
    };
    std::lock_guard<std::mutex> lk(settings_mu_);
    if (action == "disable") { std::string t = str("tool"); if (!t.empty()) disabled_.insert(t); }
    else if (action == "enable") { disabled_.erase(str("tool")); }
    else if (action == "alias") { std::string a = str("alias"), t = str("target"); if (!a.empty() && !t.empty()) aliases_[a] = t; }
    else if (action == "unalias") { aliases_.erase(str("alias")); }
    else if (action == "reset") { disabled_.clear(); aliases_.clear(); }

    json::Value out = json::Value::Object();
    out.Set("ok", json::Value::Bool(true));
    out.Set("action", json::Value::String(action));
    json::Value dis = json::Value::Array();
    for (const auto &d : disabled_) dis.Push(json::Value::String(d));
    out.Set("disabled", std::move(dis));
    json::Value al = json::Value::Object();
    for (const auto &kv : aliases_) al.Set(kv.first, json::Value::String(kv.second));
    out.Set("aliases", std::move(al));
    return out;
}

} // namespace hub
